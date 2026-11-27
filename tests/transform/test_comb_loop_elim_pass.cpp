#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "core/wolvrix.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/store.hpp"
#include "transform/comb_loop_elim.hpp"
#include "core/transform.hpp"
#include "transform/hier_flatten.hpp"
#include "transform/verify.hpp"

#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::core;

namespace
{

    int fail(const std::string &message)
    {
        std::cerr << "[comb-loop-elim-tests] " << message << '\n';
        return 1;
    }

    struct SemanticSnapshot
    {
        std::vector<wolvrix::lib::core::SemanticId> nodes;
        std::vector<wolvrix::lib::core::ValueId> endpoints;
        std::vector<std::string> names;
    };

    SemanticSnapshot addSemanticNodes(wolvrix::lib::core::Graph& graph)
    {
        using namespace wolvrix::lib::core;
        auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        SemanticSnapshot snapshot;
        for (const auto value : graph.values())
        {
            const auto name = graph.valueDisplayName(value);
            const auto node = tree.addNode(tree.root(), name);
            graph.addValueSemanticIds(value, std::span<const SemanticId>(&node, 1));
            if (const auto operation = graph.valueDef(value); operation.valid())
                graph.addOpSemanticIds(operation, std::span<const SemanticId>(&node, 1));
            snapshot.nodes.push_back(node);
            snapshot.endpoints.push_back(value);
            snapshot.names.push_back(name);
        }
        // An alias uses the same implementation. Fragment cloning must keep
        // both owners, without materializing another copy of the circuit.
        for (const auto value : graph.values())
        {
            const auto operation = graph.valueDef(value);
            if (!operation.valid() || graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::constant) continue;
            const auto node = tree.addNode(tree.root(), "shared-alias");
            graph.addValueSemanticIds(value, std::span<const SemanticId>(&node, 1));
            graph.addOpSemanticIds(operation, std::span<const SemanticId>(&node, 1));
            snapshot.nodes.push_back(node);
            snapshot.endpoints.push_back(value);
            snapshot.names.push_back("shared-alias");
            break;
        }
        return snapshot;
    }

    int verifySemanticNodes(const wolvrix::lib::core::Graph& graph,
                            const SemanticSnapshot& snapshot)
    {
        if (!graph.semanticTree() || !graph.validateSemanticTree().empty())
            return fail("False-loop repair left invalid Node membership");
        const auto& tree = *graph.semanticTree();
        if (tree.size() != snapshot.nodes.size() || !tree.isFlat())
            return fail("Physical loop fragmentation changed the named Node inventory");
        for (std::size_t i = 0; i < snapshot.nodes.size(); ++i)
        {
            const auto node = snapshot.nodes[i];
            if (!tree.contains(node) || tree.name(node) != snapshot.names[i])
                return fail("False-loop repair changed a retained Node identity");
            const auto anchors = graph.semanticNodeAnchors(node);
            if (anchors.size() != 1 || !graph.sameValueType(anchors.front(), snapshot.endpoints[i]))
                return fail("A fragment replaced a complete Node endpoint");
            if (!graph.valueDef(snapshot.endpoints[i]).valid() &&
                graph.valueDef(anchors.front()).valid())
            {
                const auto operation = graph.valueDef(anchors.front());
                const auto owners = graph.opSemanticIds(operation);
                if (std::find(owners.begin(), owners.end(), node) == owners.end())
                    return fail("A reconstructed endpoint lost its implementation owner");
            }
        }
        for (const auto operation : graph.operations())
            if (graph.opSemanticIds(operation).empty())
                return fail("False-loop repair created an operation without a Node");
        return 0;
    }

    wolvrix::lib::core::ValueId makeValue(wolvrix::lib::core::Graph &graph,
                                         const std::string &name,
                                         int32_t width)
    {
        const wolvrix::lib::core::SymbolId sym = graph.internSymbol(name);
        return graph.createValue(sym, width, false);
    }

    wolvrix::lib::core::OperationId makeSliceStatic(wolvrix::lib::core::Graph &graph,
                                                   wolvrix::lib::core::ValueId base,
                                                   wolvrix::lib::core::ValueId result,
                                                   int64_t low,
                                                   int64_t high,
                                                   const std::string &name)
    {
        const wolvrix::lib::core::SymbolId sym = graph.internSymbol(name);
        const wolvrix::lib::core::OperationId op =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceStatic, sym);
        graph.addOperand(op, base);
        graph.addResult(op, result);
        graph.setAttr(op, "sliceStart", low);
        graph.setAttr(op, "sliceEnd", high);
        return op;
    }

    wolvrix::lib::core::OperationId makeConcat(wolvrix::lib::core::Graph &graph,
                                              const std::string &name,
                                              const std::vector<wolvrix::lib::core::ValueId> &operands,
                                              wolvrix::lib::core::ValueId result)
    {
        const wolvrix::lib::core::SymbolId sym = graph.internSymbol(name);
        const wolvrix::lib::core::OperationId op =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::concat, sym);
        for (const auto operand : operands)
        {
            graph.addOperand(op, operand);
        }
        graph.addResult(op, result);
        return op;
    }

    wolvrix::lib::core::ValueId makeConst(wolvrix::lib::core::Graph &graph,
                                         const std::string &name,
                                         int32_t width,
                                         const std::string &literal)
    {
        const auto value = makeValue(graph, name, width);
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                              graph.internSymbol(name + "_op"));
        graph.addResult(op, value);
        graph.setAttr(op, "constValue", literal);
        return value;
    }

    wolvrix::lib::core::OperationId makeSliceDynamic(wolvrix::lib::core::Graph &graph,
                                                    wolvrix::lib::core::ValueId base,
                                                    wolvrix::lib::core::ValueId index,
                                                    wolvrix::lib::core::ValueId result,
                                                    int64_t width,
                                                    const std::string &name)
    {
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceDynamic,
                                              graph.internSymbol(name));
        graph.addOperand(op, base);
        graph.addOperand(op, index);
        graph.addResult(op, result);
        graph.setAttr(op, "sliceWidth", width);
        return op;
    }

    int test_false_loop_fixed(bool arrayCreate = false, bool semantic = false)
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_false");

        auto a_high = makeValue(graph, "a_high", 4);
        auto b_high = makeValue(graph, "b_high", 4);

        auto a_low_from_b = makeValue(graph, "a_low_from_b", 4);
        auto a = makeValue(graph, "a", 8);
        auto b_low_from_a = makeValue(graph, "b_low_from_a", 4);
        auto b = makeValue(graph, "b", 8);

        makeSliceStatic(graph, b, a_low_from_b, 0, 3, "slice_b_low");
        const auto concatA = makeConcat(graph, "concat_a", {a_high, a_low_from_b}, a);
        if (arrayCreate)
        {
            graph.setOpKind(concatA, ::wolvrix::lib::dialect::grh::op::arrayCreate);
            graph.replaceOperand(concatA, 0, a_low_from_b);
            graph.replaceOperand(concatA, 1, a_high);
            graph.setValueShape(a, std::vector<int64_t>{2});
        }

        makeSliceStatic(graph, a, b_low_from_a, 4, 7, "slice_a_high");
        const auto concatB = makeConcat(graph, "concat_b", {b_high, b_low_from_a}, b);
        if (arrayCreate)
        {
            graph.setOpKind(concatB, ::wolvrix::lib::dialect::grh::op::arrayCreate);
            graph.replaceOperand(concatB, 0, b_low_from_a);
            graph.replaceOperand(concatB, 1, b_high);
            graph.setValueShape(b, std::vector<int64_t>{2});
        }

        auto externalOperation = wolvrix::lib::core::OperationId::invalid();
        auto externalEndpoint = wolvrix::lib::core::ValueId::invalid();
        if (semantic && arrayCreate)
        {
            externalEndpoint = makeValue(graph, "external_consumer", 8);
            graph.setValueShape(externalEndpoint, std::vector<int64_t>{2});
            externalOperation = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                      graph.internSymbol("consume_a"));
            graph.addOperand(externalOperation, a);
            graph.addResult(externalOperation, externalEndpoint);
            graph.bindOutputPort("external_consumer", externalEndpoint);
        }
        const auto snapshot = semantic ? addSemanticNodes(graph) : SemanticSnapshot{};
        if (semantic) {
            const auto reference = [&](auto source, auto target, auto operation, uint32_t index) {
                graph.addSemanticBoundaryUse({graph.valueSemanticIds(source).front(),
                    graph.valueSemanticIds(target).front(), source, operation, index, "data"});
            };
            reference(a_high, a, concatA, arrayCreate ? 1u : 0u);
            reference(a_low_from_b, a, concatA, arrayCreate ? 0u : 1u);
            reference(b_high, b, concatB, arrayCreate ? 1u : 0u);
            reference(b_low_from_a, b, concatB, arrayCreate ? 0u : 1u);
            reference(b, a_low_from_b, graph.valueDef(a_low_from_b), 0);
            reference(a, b_low_from_a, graph.valueDef(b_low_from_a), 0);
            if (externalOperation.valid()) reference(a, externalEndpoint, externalOperation, 0);
        }
        const auto externalState = externalEndpoint.valid() ?
            graph.semanticNodeState(graph.valueSemanticIds(externalEndpoint).front()) :
            wolvrix::lib::core::SemanticNodeState{};
        auto plainDesign = design.clone();
        CombLoopElimOptions options;
        std::filesystem::path tracePath;
        std::filesystem::path publicDirectory;
        std::unique_ptr<::wolvrix::lib::transform::SemanticNodeExchange> publicExchange;
        if (semantic)
        {
            tracePath = std::filesystem::path(WOLF_SV_TEST_ARTIFACT_DIR) /
                (arrayCreate ? "comb-f29-array.jsonl" : "comb-f29-scalar.jsonl");
            options.traceSemanticNodes = tracePath.string();
            ::wolvrix::lib::transform::SemanticExchangeOptions publicOptions;
            publicDirectory = std::filesystem::path(WOLF_SV_TEST_ARTIFACT_DIR) /
                (arrayCreate ? "comb-f29-array-public" : "comb-f29-scalar-public");
            publicOptions.directory = publicDirectory;
            publicOptions.pass = "comb-loop-elim";
            publicOptions.initialStage = "before-comb-loop-elim";
            publicExchange = std::make_unique<::wolvrix::lib::transform::SemanticNodeExchange>(graph, std::move(publicOptions));
        }
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>(options));

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected comb-loop-elim to succeed");
        }
        if (!res.changed)
        {
            return fail("Expected comb-loop-elim to report changes for false loop");
        }
        if (publicExchange)
        {
            publicExchange->finish("after-comb-loop-elim");
            if (!publicExchange->finished() || graph.semanticTree()->size() != (arrayCreate ? 8u : 7u))
                return fail("Actual comb public exchange changed the retained Node inventory");
        }
        bool foundResolvedInfo = false;
        bool foundSummaryInfo = false;
        for (const auto &msg : diags.messages())
        {
            if (msg.passName != "comb-loop-elim")
            {
                continue;
            }
            if (msg.kind == PassDiagnosticKind::Warning)
            {
                return fail("Expected fixed false loop to avoid warning diagnostics");
            }
            if (msg.kind == PassDiagnosticKind::Info &&
                msg.message.find("comb-loop-elim resolved false loops") != std::string::npos)
            {
                foundResolvedInfo = true;
            }
            if (msg.kind == PassDiagnosticKind::Info &&
                msg.message.find("comb-loop-elim summary") != std::string::npos)
            {
                foundSummaryInfo = true;
            }
        }
        if (!foundResolvedInfo)
        {
            return fail("Expected fixed false loop to emit an info diagnostic");
        }
        if (!foundSummaryInfo)
        {
            return fail("Expected fixed false loop to emit an info summary diagnostic");
        }

        CombLoopElimOptions verifyOptions;
        verifyOptions.fixFalseLoops = false;
        PassManager verifyManager;
        verifyManager.addPass(std::make_unique<CombLoopElimPass>(verifyOptions));

        PassDiagnostics verifyDiags;
        PassManagerResult verifyRes{};
        try
        {
            verifyRes = verifyManager.run(design, verifyDiags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during verify run: ") + ex.what());
        }
        if (!verifyRes.success || verifyDiags.hasError())
        {
            return fail("Expected comb-loop-elim to succeed during verify run");
        }
        for (const auto &msg : verifyDiags.messages())
        {
            if (msg.passName == "comb-loop-elim" &&
                msg.message.find("comb loop detected") != std::string::npos)
            {
                return fail("Expected no comb-loop warnings after split");
            }
        }

        if (semantic)
        {
            if (const int checked = verifySemanticNodes(graph, snapshot)) return checked;
            for (const auto& pair : {std::pair{a_high, a}, std::pair{b_high, b}}) {
                const auto sourceIndex = std::find(snapshot.endpoints.begin(), snapshot.endpoints.end(), pair.first) - snapshot.endpoints.begin();
                const auto targetIndex = std::find(snapshot.endpoints.begin(), snapshot.endpoints.end(), pair.second) - snapshot.endpoints.begin();
                const auto source = snapshot.nodes.at(sourceIndex);
                const auto target = snapshot.nodes.at(targetIndex);
                std::size_t matches = 0;
                for (const auto& reference : graph.semanticBoundaryUsesForNode(target))
                    if (reference.source == source) {
                        ++matches;
                        if (reference.value != pair.first || !reference.user ||
                            reference.operandIndex >= graph.opOperands(reference.user).size() ||
                            graph.opOperands(reference.user)[reference.operandIndex] != pair.first)
                            return fail("Fragmentation attached an old named source to a reordered operand slot");
                    }
                if (matches != 1) return fail("Fragmentation lost or duplicated an actual named input reference");
            }
            std::size_t publicNodeEdits = 0, publicConnectionBefore = 0, publicConnectionAfter = 0;
            std::ifstream publicRecords(publicDirectory / "evolution.tsv");
            for (std::string line; std::getline(publicRecords, line);)
            {
                std::array<std::string, 9> columns;
                std::istringstream row(line);
                for (auto& column : columns) std::getline(row, column, '\t');
                if (columns[0] != "edit") continue;
                if (columns[5] == "node") ++publicNodeEdits;
                if (columns[5] == "connection" && columns[6] == "before") ++publicConnectionBefore;
                if (columns[5] == "connection" && columns[6] == "after") ++publicConnectionAfter;
            }
            if (publicNodeEdits != 0)
                return fail("Internal operation changes must not rewrite unchanged public Node definitions");
            if (publicConnectionBefore == 0 || publicConnectionAfter == 0)
                return fail("Public exchange omitted the changed dependency boundary");
            PassManager plainManager;
            plainManager.addPass(std::make_unique<CombLoopElimPass>());
            PassDiagnostics plainDiagnostics;
            if (!plainManager.run(plainDesign, plainDiagnostics).success)
                return fail("Untraced semantic repair failed");
            wolvrix::lib::core::StoreJson writer;
            wolvrix::lib::core::StoreOptions storeOptions;
            storeOptions.topOverrides = {graph.symbol()};
            const auto tracedJson = writer.storeToString(design, storeOptions);
            const auto plainJson = writer.storeToString(plainDesign, storeOptions);
            if (!tracedJson || !plainJson || tracedJson != plainJson)
                return fail("Enabling Node evolution changed the ordinary graph or SemanticTree");
            std::ifstream input(tracePath);
            const std::string trace((std::istreambuf_iterator<char>(input)), {});
            if (trace.empty() || trace.find("false_loop_") == std::string::npos)
                return fail("Semantic loop trace omitted its rewrite reason");
            if (!std::regex_search(trace, std::regex(R"("action"\s*:\s*"replace")")) ||
                std::regex_search(trace, std::regex(R"json("action"\s*:\s*"(add|delete)")json")) ||
                !std::regex_search(trace, std::regex(R"("replayComplete"\s*:\s*true)")))
                return fail("Internal loop fragments must produce complete same-identity replace evidence");
            if (externalOperation.valid())
            {
                if (graph.opOperands(externalOperation).front() == a ||
                    graph.semanticNodeState(externalState.id) != externalState)
                    return fail("Expected an external consumer rewrite with unchanged Node members and anchor");
                std::ifstream records(tracePath);
                bool recordedExternalRewrite = false;
                for (std::string line; std::getline(records, line);)
                    if (std::regex_search(line, std::regex(R"("record"\s*:\s*"event")")) &&
                        std::regex_search(line, std::regex(R"("name"\s*:\s*"external_consumer")")) &&
                        line.find("false_loop_internal_fragmentation") != std::string::npos)
                        recordedExternalRewrite = true;
                if (!recordedExternalRewrite)
                    return fail("Rewriting an external consumer omitted its unchanged-identity Node event");
            }
        }
        return 0;
    }

    int test_semantic_loop_split(bool twoState = false)
    {
        using namespace wolvrix::lib::core;
        Design design;
        auto &graph = design.createGraph("g_semantic");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "g_semantic");
        const auto node = tree.addNode(tree.root(), "value");
        const auto value = makeValue(graph, "value", 1);
        if (twoState) {
            auto type = graph.valueLogicalType(value);
            type.domain = LogicDomain::TwoState;
            graph.setValueLogicalType(value, type);
        }
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot);
        graph.addOperand(op, value);
        graph.addResult(op, value);
        graph.setOpSemanticIds(op, std::span<const SemanticId>(&node, 1));
        graph.setValueSemanticIds(value, std::span<const SemanticId>(&node, 1));
        graph.addSemanticBoundaryUse({node, node, value, op, 0, "data"});
        const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || result.changed || diagnostics.hasError() || !stamp.matches(graph) ||
            !graph.validateSemanticTree().empty())
            return fail("A true loop must preserve existing Node identity and membership");
        CombLoopElimOptions options;
        options.failOnTrueLoop = true;
        PassManager failing;
        failing.addPass(std::make_unique<CombLoopElimPass>(options));
        PassDiagnostics failingDiagnostics;
        if (failing.run(design, failingDiagnostics).success || !stamp.matches(graph))
            return fail("True-loop failure changed the semantic graph");
        return 0;
    }

    int test_semantic_acyclic_identity()
    {
        using namespace wolvrix::lib::core;
        Design design;
        auto& graph = design.createGraph("semantic_acyclic");
        const auto input = makeValue(graph, "input", 8);
        const auto output = makeValue(graph, "output", 8);
        graph.bindInputPort("input", input);
        graph.bindOutputPort("output", output);
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot);
        graph.addOperand(operation, input);
        graph.addResult(operation, output);
        const auto snapshot = addSemanticNodes(graph);
        const auto stamp = DesignStamp::capture(graph);
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || result.changed || !stamp.matches(graph))
            return fail("An acyclic semantic graph must remain unchanged");
        return verifySemanticNodes(graph, snapshot);
    }

    int test_graph_selection()
    {
        wolvrix::lib::core::Design source;
        for (const auto name : {"selected", "excluded"}) {
            auto& graph = source.createGraph(name);
            const auto value = makeValue(graph, "feedback", 1);
            const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot);
            graph.addOperand(op, value); graph.addResult(op, value);
        }
        CombLoopElimOptions options;
        options.failOnTrueLoop = true; options.fixFalseLoops = false;
        options.outputKey = "selected-loops";
        options.graphSelection = std::make_shared<const std::unordered_set<std::string>>(
            std::initializer_list<std::string>{"selected"});
        std::vector<std::string> expected;
        for (const std::size_t threads : {1, 2, 4, 10}) {
            auto design = source.clone();
            SessionStore session;
            PassManagerOptions managerOptions;
            managerOptions.graphThreads = threads; managerOptions.session = &session;
            PassManager manager(managerOptions);
            manager.addPass(std::make_unique<CombLoopElimPass>(options));
            PassDiagnostics diagnostics;
            if (manager.run(design, diagnostics).success) return fail("Selected true loop was accepted");
            const auto& reports = requireSessionValue<std::vector<CombLoopReport>>(&session, "selected-loops");
            if (reports.size() != 1 || reports.front().graphName != "selected")
                return fail("Loop selection leaked an excluded graph report");
            std::vector<std::string> actual;
            for (const auto& entry : diagnostics.messages()) actual.push_back(entry.context + ":" + entry.message);
            if (threads == 1) expected = actual;
            else if (actual != expected) return fail("Parallel loop selection changed diagnostics or global summary");
        }
        return 0;
    }

    int test_true_loop_reported()
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_true");

        auto a = makeValue(graph, "a", 1);
        auto x = makeValue(graph, "x", 1);
        auto y = makeValue(graph, "y", 1);

        const auto xorOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor,
                                                 graph.internSymbol("xor_xy"));
        graph.addOperand(xorOp, a);
        graph.addOperand(xorOp, y);
        graph.addResult(xorOp, x);

        const auto notOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                 graph.internSymbol("not_x"));
        graph.addOperand(notOp, x);
        graph.addResult(notOp, y);

        CombLoopElimOptions options;
        options.fixFalseLoops = false;
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>(options));

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected comb-loop-elim to succeed with warnings");
        }
        if (res.changed)
        {
            return fail("Expected comb-loop-elim to avoid changes for true loop");
        }

        bool foundWarning = false;
        bool foundSummaryInfo = false;
        for (const auto &msg : diags.messages())
        {
            if (msg.passName != "comb-loop-elim")
            {
                continue;
            }
            if (msg.kind == PassDiagnosticKind::Warning &&
                msg.message.find("comb loop detected") != std::string::npos)
            {
                foundWarning = true;
            }
            if (msg.kind == PassDiagnosticKind::Info &&
                msg.message.find("comb-loop-elim summary") != std::string::npos)
            {
                foundSummaryInfo = true;
            }
        }
        if (!foundWarning)
        {
            return fail("Expected comb-loop-elim warning for true loop");
        }
        if (!foundSummaryInfo)
        {
            return fail("Expected comb-loop-elim info summary for true loop");
        }
        return 0;
    }

    int test_sparse_dependency_graphs()
    {
        using namespace wolvrix::lib::core;
        for (const bool cyclic : {false, true})
        {
            Design design;
            design.createGraph("empty");
            auto& graph = design.createGraph("sparse");
            const auto first = makeValue(graph, "first", 1);
            const auto firstHole = makeValue(graph, "first_hole", 1);
            const auto second = makeValue(graph, "second", 1);
            const auto secondHole = makeValue(graph, "second_hole", 1);
            const auto last = makeValue(graph, "last", 1);
            const auto tail = makeValue(graph, "erased_tail", 1);
            if (!graph.eraseValue(firstHole) || !graph.eraseValue(secondHole) || !graph.eraseValue(tail))
                return fail("Could not create sparse dependency fixture");
            const auto connect = [&](ValueId input, ValueId output) {
                const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot);
                graph.addOperand(operation, input);
                graph.addResult(operation, output);
            };
            connect(last, first);
            connect(first, second);
            if (cyclic) connect(second, last);
            const auto before = DesignStamp::capture(graph);
            SessionStore session;
            PassManagerOptions managerOptions;
            managerOptions.session = &session;
            CombLoopElimOptions options;
            options.fixFalseLoops = false;
            options.failOnTrueLoop = true;
            options.outputKey = "sparse-loops";
            PassManager manager(managerOptions);
            manager.addPass(std::make_unique<CombLoopElimPass>(options));
            PassDiagnostics diagnostics;
            const auto outcome = manager.run(design, diagnostics);
            if (outcome.success == cyclic || outcome.changed || diagnostics.hasError() || !before.matches(graph))
                return fail("Sparse dependency analysis changed the graph or loop outcome");
            const auto& reports = requireSessionValue<std::vector<CombLoopReport>>(&session, "sparse-loops");
            if (reports.size() != std::size_t(cyclic) ||
                (cyclic && (reports.front().graphName != "sparse" || reports.front().status != "true" ||
                            reports.front().loopValues != std::vector<ValueId>{first, second, last})))
                return fail("Sparse dependency analysis lost a real loop or reported the empty graph");
        }
        return 0;
    }

    int test_fix_iteration_limit(std::size_t maxIterations, bool includeTrueLoop,
                                 bool fixFalseLoops = true)
    {
        using namespace wolvrix::lib::core;
        Design design;
        auto& graph = design.createGraph("iteration_limit");
        const auto input = makeValue(graph, "input", 1);
        const auto output = makeValue(graph, "output", 1);
        const auto bus = makeValue(graph, "bus", 2);
        graph.bindInputPort("input", input);
        graph.bindOutputPort("output", output);
        // The aggregate dependency is cyclic, but output only reads input.
        makeConcat(graph, "bus_concat", {output, input}, bus);
        const auto select = makeSliceStatic(graph, bus, output, 0, 0, "select_input");
        auto feedback = ValueId::invalid();
        auto invert = OperationId::invalid();
        if (includeTrueLoop)
        {
            feedback = makeValue(graph, "true_feedback", 1);
            invert = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot, graph.internSymbol("invert_feedback"));
            graph.addOperand(invert, feedback);
            graph.addResult(invert, feedback);
        }
        const auto before = DesignStamp::capture(graph);
        SessionStore session;
        PassManagerOptions managerOptions;
        managerOptions.session = &session;
        CombLoopElimOptions options;
        options.maxFixIterations = maxIterations;
        options.fixFalseLoops = fixFalseLoops;
        options.failOnTrueLoop = true;
        options.outputKey = "limited-loops";
        PassManager manager(managerOptions);
        manager.addPass(std::make_unique<CombLoopElimPass>(options));
        PassDiagnostics diagnostics;
        const auto outcome = manager.run(design, diagnostics);
        const bool repaired = fixFalseLoops && maxIterations > 0;
        const std::string context = "max-fix=" + std::to_string(maxIterations) +
            " fix=" + std::to_string(fixFalseLoops) + " true-loop=" + std::to_string(includeTrueLoop);
        if (outcome.success != (repaired && !includeTrueLoop) || outcome.changed != repaired ||
            diagnostics.hasError())
            return fail("Iteration limit changed the expected repair/failure result: " + context);
        if (!repaired && !before.matches(graph))
            return fail("A disabled or exhausted repair modified the graph: " + context);
        if (repaired && (graph.opKind(select) != ::wolvrix::lib::dialect::grh::op::assign ||
                         graph.opOperands(select).size() != 1 || graph.opOperands(select).front() != input))
            return fail("The last permitted iteration did not publish the repaired dependency: " + context);
        if (includeTrueLoop && (graph.opKind(invert) != ::wolvrix::lib::dialect::grh::op::bitNot ||
                               graph.opOperands(invert).front() != feedback ||
                               graph.opResults(invert).front() != feedback))
            return fail("Repairing an independent false loop changed real feedback: " + context);

        const auto& reports = requireSessionValue<std::vector<CombLoopReport>>(&session, "limited-loops");
        std::size_t falseWarnings = 0, trueWarnings = 0, fixedReports = 0;
        for (const auto& report : reports)
        {
            if (report.status == "false-fixed")
            {
                ++fixedReports;
                continue;
            }
            if (report.diagnosticKind != "warning")
                return fail("Unexpected loop report after a limited repair: " + context);
            if (includeTrueLoop &&
                std::find(report.loopValues.begin(), report.loopValues.end(), feedback) != report.loopValues.end())
            {
                if (report.status != "true" || report.loopValues.size() != 1)
                    return fail("Final analysis misclassified real feedback: " + context);
                ++trueWarnings;
            }
            else
            {
                if (std::find(report.loopValues.begin(), report.loopValues.end(), output) == report.loopValues.end() ||
                    report.status != (fixFalseLoops ? "false-candidate-unresolved" : "true"))
                    return fail("Final analysis changed no-fix/unresolved diagnostics: " + context);
                ++falseWarnings;
            }
        }
        if (fixedReports != std::size_t(repaired) || falseWarnings != std::size_t(!repaired) ||
            trueWarnings != std::size_t(includeTrueLoop))
            return fail("Final reports describe a stale graph at the iteration limit: " + context);
        const std::string expectedSummary = "loops=" + std::to_string(1 + std::size_t(includeTrueLoop)) +
            " true=" + std::to_string(includeTrueLoop) + " false=1 false-fixed=" + std::to_string(repaired);
        if (std::none_of(diagnostics.messages().begin(), diagnostics.messages().end(), [&](const auto& message) {
                return message.message.find("comb-loop-elim summary " + expectedSummary) != std::string::npos;
            }))
            return fail("Final classification overwrote the initial loop summary: " + context);

        if (repaired)
        {
            // Re-analyze the actual changed graph after the last allowed iteration.
            const auto repairedStamp = DesignStamp::capture(graph);
            options.fixFalseLoops = false;
            options.outputKey = "remaining-loops";
            PassManager verify(managerOptions);
            verify.addPass(std::make_unique<CombLoopElimPass>(options));
            PassDiagnostics verifyDiagnostics;
            const auto verified = verify.run(design, verifyDiagnostics);
            const auto& remaining = requireSessionValue<std::vector<CombLoopReport>>(&session, "remaining-loops");
            if (verified.success == includeTrueLoop || verified.changed || verifyDiagnostics.hasError() ||
                !repairedStamp.matches(graph) || remaining.size() != std::size_t(includeTrueLoop))
                return fail("A fresh analysis disagrees with final limited-iteration validation: " + context);
            if (includeTrueLoop && (remaining.front().status != "true" ||
                                   remaining.front().loopValues != std::vector<ValueId>{feedback}))
                return fail("Fresh analysis did not retain exactly the true self-loop: " + context);
        }
        return 0;
    }

    int test_false_loop_dynamic_slice_nested_offset()
    {
        using namespace wolvrix::lib::core;
        for (const int64_t index : {0, 11})
        {
            Design design;
            Graph &graph = design.createGraph("g_dyn_nested_offset");
            const auto input = makeValue(graph, "input", 20);
            const auto output = makeValue(graph, "output", 1);
            const auto bus = makeValue(graph, "bus", 21);
            const auto lane = makeValue(graph, "lane", 12);
            graph.bindInputPort("input", input);
            graph.bindOutputPort("output", output);

            // bus = {input, output}; lane = bus[20:9] = input[19:8].
            // The apparent cycle vanishes when the slices select input.
            makeConcat(graph, "bus_concat", {input, output}, bus);
            makeSliceStatic(graph, bus, lane, 9, 20, "lane_slice");
            const auto selector = makeConst(graph, "selector", 4, "4'd" + std::to_string(index));
            const auto select = makeSliceDynamic(graph, lane, selector, output, 1, "select");

            PassManager manager;
            manager.addPass(std::make_unique<CombLoopElimPass>());
            manager.addPass(std::make_unique<GrhVerifyPass>());
            PassDiagnostics diagnostics;
            const auto result = manager.run(design, diagnostics);
            if (!result.success || diagnostics.hasError())
                return fail("Nested constant-index slice should eliminate the false loop");

            const auto rewritten = graph.getOperation(select);
            if (rewritten.kind() != ::wolvrix::lib::dialect::grh::op::sliceStatic ||
                rewritten.operands().size() != 1 || rewritten.operands()[0] != input)
                return fail("Retargeted constant-index slice must select the input with a static offset");
            const auto low = rewritten.attr("sliceStart");
            const auto high = rewritten.attr("sliceEnd");
            if (!low || !high || std::get<int64_t>(*low) != index + 8 ||
                std::get<int64_t>(*high) != index + 8 || rewritten.attr("sliceWidth"))
                return fail("Retargeted nested slice lost its input[19:8] offset");
        }
        return 0;
    }

    int test_false_loop_dynamic_slice_retargeted()
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_dyn_false");

        const auto ext = makeValue(graph, "ext", 1);
        graph.bindInputPort("ext", ext);

        const auto low = makeValue(graph, "low", 1);
        const auto hi = makeValue(graph, "hi", 1);
        const auto busView = makeValue(graph, "bus_view", 2);
        const auto bus = makeValue(graph, "bus", 2);
        const auto idx0 = makeConst(graph, "idx0", 32, "32'd0");

        const auto notOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                 graph.internSymbol("not_low"));
        graph.addOperand(notOp, low);
        graph.addResult(notOp, hi);

        makeConcat(graph, "concat_bus_view", {hi, ext}, busView);
        const auto assignBus = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                     graph.internSymbol("assign_bus"));
        graph.addOperand(assignBus, busView);
        graph.addResult(assignBus, bus);

        const auto sliceOp = makeSliceDynamic(graph, bus, idx0, low, 1, "slice_low");

        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during dynamic false-loop run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected dynamic false-loop case to succeed");
        }
        if (!res.changed)
        {
            return fail("Expected dynamic false-loop case to report changes");
        }

        const auto rewritten = graph.getOperation(sliceOp);
        if (rewritten.kind() != ::wolvrix::lib::dialect::grh::op::assign)
        {
            return fail("Expected dynamic slice to retarget into a direct assign");
        }
        if (rewritten.operands().size() != 1 || rewritten.operands()[0] != ext)
        {
            return fail("Expected retargeted assign to use the selected concat operand");
        }
        if (rewritten.attr("sliceWidth") || rewritten.attr("sliceStart") || rewritten.attr("sliceEnd"))
        {
            return fail("Expected retargeted assign to drop slice attributes");
        }

        bool foundRetargetInfo = false;
        for (const auto &msg : diags.messages())
        {
            if (msg.passName != "comb-loop-elim" || msg.kind != PassDiagnosticKind::Info)
            {
                continue;
            }
            if (msg.message.find("retargeted-slices=") != std::string::npos)
            {
                foundRetargetInfo = true;
            }
            if (msg.message.find("resolved false loops") != std::string::npos &&
                msg.message.find("split-values=0") == std::string::npos)
            {
                return fail("Expected dynamic retarget fast path to avoid generic value splitting");
            }
        }
        if (!foundRetargetInfo)
        {
            return fail("Expected dynamic false-loop case to report retargeted slices");
        }

        CombLoopElimOptions verifyOptions;
        verifyOptions.fixFalseLoops = false;
        PassManager verifyManager;
        verifyManager.addPass(std::make_unique<CombLoopElimPass>(verifyOptions));

        PassDiagnostics verifyDiags;
        PassManagerResult verifyRes{};
        try
        {
            verifyRes = verifyManager.run(design, verifyDiags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during dynamic verify run: ") + ex.what());
        }
        if (!verifyRes.success || verifyDiags.hasError())
        {
            return fail("Expected dynamic verify run to succeed");
        }
        for (const auto &msg : verifyDiags.messages())
        {
            if (msg.passName == "comb-loop-elim" &&
                msg.message.find("comb loop detected") != std::string::npos)
            {
                return fail("Expected no comb-loop warnings after dynamic slice retarget");
            }
        }

        return 0;
    }

    int test_false_loop_bitwise_partition_propagation()
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_bitwise_false");

        const auto mask = makeValue(graph, "mask", 6);
        const auto ext = makeValue(graph, "ext", 4);
        graph.bindInputPort("mask", mask);
        graph.bindInputPort("ext", ext);

        const auto y = makeValue(graph, "y", 6);
        const auto x = makeValue(graph, "x", 6);
        const auto mid = makeValue(graph, "mid", 2);

        const auto xorOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor,
                                                 graph.internSymbol("xor_y_mask"));
        graph.addOperand(xorOp, y);
        graph.addOperand(xorOp, mask);
        graph.addResult(xorOp, x);

        makeSliceStatic(graph, x, mid, 1, 2, "slice_x_mid");
        makeConcat(graph, "concat_y", {mid, ext}, y);

        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during bitwise false-loop run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected bitwise false-loop case to succeed");
        }
        if (!res.changed)
        {
            return fail("Expected bitwise false-loop case to report changes");
        }

        bool foundSplitInfo = false;
        for (const auto &msg : diags.messages())
        {
            if (msg.passName != "comb-loop-elim")
            {
                continue;
            }
            if (msg.kind == PassDiagnosticKind::Warning)
            {
                return fail("Expected bitwise false-loop case to avoid warning diagnostics");
            }
            if (msg.kind == PassDiagnosticKind::Info &&
                msg.message.find("resolved false loops") != std::string::npos &&
                msg.message.find("split-values=0") == std::string::npos)
            {
                foundSplitInfo = true;
            }
        }
        if (!foundSplitInfo)
        {
            return fail("Expected bitwise false-loop case to use value splitting");
        }

        CombLoopElimOptions verifyOptions;
        verifyOptions.fixFalseLoops = false;
        PassManager verifyManager;
        verifyManager.addPass(std::make_unique<CombLoopElimPass>(verifyOptions));

        PassDiagnostics verifyDiags;
        PassManagerResult verifyRes{};
        try
        {
            verifyRes = verifyManager.run(design, verifyDiags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during bitwise verify run: ") + ex.what());
        }
        if (!verifyRes.success || verifyDiags.hasError())
        {
            return fail("Expected bitwise verify run to succeed");
        }
        for (const auto &msg : verifyDiags.messages())
        {
            if (msg.passName == "comb-loop-elim" &&
                msg.message.find("comb loop detected") != std::string::npos)
            {
                return fail("Expected no comb-loop warnings after bitwise split");
            }
        }

        return 0;
    }

    int test_false_loop_compare_split()
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_compare_false");

        const auto mask = makeValue(graph, "mask", 4);
        const auto ext = makeValue(graph, "ext", 3);
        const auto rhs = makeConst(graph, "rhs", 3, "3'h3");
        graph.bindInputPort("mask", mask);
        graph.bindInputPort("ext", ext);

        const auto y = makeValue(graph, "y", 4);
        const auto x = makeValue(graph, "x", 4);
        const auto low = makeValue(graph, "low", 3);
        const auto bit = makeValue(graph, "bit", 1);

        const auto xorOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor,
                                                 graph.internSymbol("xor_y_mask"));
        graph.addOperand(xorOp, y);
        graph.addOperand(xorOp, mask);
        graph.addResult(xorOp, x);

        makeSliceStatic(graph, x, low, 0, 2, "slice_x_low");

        const auto eqOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::eq,
                                                graph.internSymbol("eq_x_rhs"));
        graph.addOperand(eqOp, low);
        graph.addOperand(eqOp, rhs);
        graph.addResult(eqOp, bit);

        makeConcat(graph, "concat_y", {bit, ext}, y);

        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during compare false-loop run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected compare false-loop case to succeed");
        }
        if (!res.changed)
        {
            return fail("Expected compare false-loop case to report changes");
        }
        for (const auto &msg : diags.messages())
        {
            if (msg.passName == "comb-loop-elim" && msg.kind == PassDiagnosticKind::Warning)
            {
                return fail("Expected compare false-loop case to avoid warning diagnostics");
            }
        }
        return 0;
    }

    int test_false_loop_replicate_split()
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_replicate_false");

        const auto ext = makeValue(graph, "ext", 2);
        graph.bindInputPort("ext", ext);

        const auto y = makeValue(graph, "y", 4);
        const auto low = makeValue(graph, "low", 1);
        const auto repeated = makeValue(graph, "repeated", 2);

        makeSliceStatic(graph, y, low, 0, 0, "slice_y_low");

        const auto repOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::replicate,
                                                 graph.internSymbol("rep_low"));
        graph.addOperand(repOp, low);
        graph.addResult(repOp, repeated);
        graph.setAttr(repOp, "rep", int64_t{2});

        makeConcat(graph, "concat_y", {repeated, ext}, y);

        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during replicate false-loop run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected replicate false-loop case to succeed");
        }
        if (!res.changed)
        {
            return fail("Expected replicate false-loop case to report changes");
        }
        for (const auto &msg : diags.messages())
        {
            if (msg.passName == "comb-loop-elim" && msg.kind == PassDiagnosticKind::Warning)
            {
                return fail("Expected replicate false-loop case to avoid warning diagnostics");
            }
        }
        return 0;
    }

    int test_false_loop_reduce_split()
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_reduce_false");

        const auto ext = makeValue(graph, "ext", 2);
        graph.bindInputPort("ext", ext);

        const auto y = makeValue(graph, "y", 4);
        const auto low = makeValue(graph, "low", 1);
        const auto high = makeValue(graph, "high", 1);
        const auto pair = makeValue(graph, "pair", 2);
        const auto bit = makeValue(graph, "bit", 1);

        makeSliceStatic(graph, y, low, 0, 0, "slice_y_low");
        makeSliceStatic(graph, y, high, 1, 1, "slice_y_high");
        makeConcat(graph, "concat_pair", {high, low}, pair);

        const auto reduceOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::reduceAnd,
                                                    graph.internSymbol("reduce_pair"));
        graph.addOperand(reduceOp, pair);
        graph.addResult(reduceOp, bit);

        makeConcat(graph, "concat_y", {bit, ext, high}, y);

        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during reduce false-loop run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected reduce false-loop case to succeed");
        }
        if (!res.changed)
        {
            return fail("Expected reduce false-loop case to report changes");
        }
        for (const auto &msg : diags.messages())
        {
            if (msg.passName == "comb-loop-elim" && msg.kind == PassDiagnosticKind::Warning)
            {
                return fail("Expected reduce false-loop case to avoid warning diagnostics");
            }
        }
        return 0;
    }

    wolvrix::lib::core::ValueId makeArrayValue(wolvrix::lib::core::Graph &graph,
                                              const std::string &name,
                                              int32_t elementWidth,
                                              std::vector<int64_t> shape)
    {
        int64_t total = elementWidth;
        for (const int64_t dim : shape)
        {
            total *= dim;
        }
        const wolvrix::lib::core::SymbolId sym = graph.internSymbol(name);
        return graph.createValue(sym, static_cast<int32_t>(total), false,
                                 wolvrix::lib::core::ValueType::Logic, shape);
    }

    wolvrix::lib::core::OperationId makeSliceArray(wolvrix::lib::core::Graph &graph,
                                                  wolvrix::lib::core::ValueId base,
                                                  const std::vector<wolvrix::lib::core::ValueId> &indices,
                                                  wolvrix::lib::core::ValueId result,
                                                  const std::string &name)
    {
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray,
                                              graph.internSymbol(name));
        graph.addOperand(op, base);
        for (const auto index : indices)
        {
            graph.addOperand(op, index);
        }
        graph.addResult(op, result);
        return op;
    }

    wolvrix::lib::core::OperationId makeUnaryOp(wolvrix::lib::core::Graph &graph,
                                               wolvrix::lib::core::OperationKind kind,
                                               wolvrix::lib::core::ValueId operand,
                                               wolvrix::lib::core::ValueId result,
                                               const std::string &name)
    {
        const auto op = graph.createOperation(kind, graph.internSymbol(name));
        graph.addOperand(op, operand);
        graph.addResult(op, result);
        return op;
    }

    wolvrix::lib::core::OperationId makeBinaryOp(wolvrix::lib::core::Graph &graph,
                                                wolvrix::lib::core::OperationKind kind,
                                                wolvrix::lib::core::ValueId lhs,
                                                wolvrix::lib::core::ValueId rhs,
                                                wolvrix::lib::core::ValueId result,
                                                const std::string &name)
    {
        const auto op = graph.createOperation(kind, graph.internSymbol(name));
        graph.addOperand(op, lhs);
        graph.addOperand(op, rhs);
        graph.addResult(op, result);
        return op;
    }

    // Shared checker: a second pass run with fixing disabled must observe no
    // remaining loop, and the graph must stay verifier-clean.
    int verifyLoopFreeAndLegal(wolvrix::lib::core::Design &design, const std::string &caseName)
    {
        CombLoopElimOptions verifyOptions;
        verifyOptions.fixFalseLoops = false;
        PassManager verifyManager;
        verifyManager.addPass(std::make_unique<CombLoopElimPass>(verifyOptions));
        PassDiagnostics verifyDiags;
        try
        {
            const PassManagerResult verifyRes = verifyManager.run(design, verifyDiags);
            if (!verifyRes.success || verifyDiags.hasError())
            {
                return fail(caseName + ": verify run failed");
            }
        }
        catch (const std::exception &ex)
        {
            return fail(caseName + ": exception during verify run: " + ex.what());
        }
        for (const auto &msg : verifyDiags.messages())
        {
            if (msg.passName == "comb-loop-elim" &&
                msg.message.find("comb loop detected") != std::string::npos)
            {
                return fail(caseName + ": expected no comb-loop warnings after split");
            }
        }

        PassManager grhVerifyManager;
        grhVerifyManager.addPass(std::make_unique<wolvrix::lib::transform::GrhVerifyPass>());
        PassDiagnostics grhVerifyDiags;
        try
        {
            const PassManagerResult verifyRes = grhVerifyManager.run(design, grhVerifyDiags);
            if (!verifyRes.success || grhVerifyDiags.hasError())
            {
                return fail(caseName + ": grh.verify failed after comb-loop-elim");
            }
        }
        catch (const std::exception &ex)
        {
            return fail(caseName + ": exception during grh.verify: " + ex.what());
        }
        return 0;
    }

    slang::SVInt evaluateCombArrayUpdateResult(const wolvrix::lib::core::Graph& graph,
                                         wolvrix::lib::core::ValueId result,
                                         std::unordered_map<wolvrix::lib::core::ValueId, slang::SVInt,
                                                            wolvrix::lib::core::ValueIdHash> values)
    {
        using namespace wolvrix::lib::core;
        std::unordered_set<ValueId, ValueIdHash> active;
        std::function<slang::SVInt(ValueId)> evaluate = [&](ValueId value) -> slang::SVInt {
            if (const auto found = values.find(value); found != values.end()) return found->second;
            if (!active.insert(value).second) throw std::runtime_error("cycle after CombArrayUpdate repair");
            const auto operation = graph.valueDef(value);
            if (!operation.valid()) throw std::runtime_error("unbound CombArrayUpdate test input");
            const auto op = graph.getOperation(operation);
            std::vector<slang::SVInt> operands;
            for (const auto operand : op.operands()) operands.push_back(evaluate(operand));
            auto output = slang::SVInt(graph.valueWidth(value), 0, graph.valueSigned(value));
            switch (op.kind())
            {
            case ::wolvrix::lib::dialect::grh::op::constant:
                output = slang::SVInt::fromString(std::get<std::string>(*op.attr("constValue")));
                break;
            case ::wolvrix::lib::dialect::grh::op::assign: output = operands.front(); break;
            case ::wolvrix::lib::dialect::grh::op::concat: output = slang::SVInt::concat(operands); break;
            case ::wolvrix::lib::dialect::grh::op::sliceStatic:
                output = operands.front().slice(static_cast<int32_t>(std::get<int64_t>(*op.attr("sliceEnd"))),
                                                static_cast<int32_t>(std::get<int64_t>(*op.attr("sliceStart"))));
                break;
            case ::wolvrix::lib::dialect::grh::op::mux:
                output = slang::SVInt::conditional(operands[0], operands[1], operands[2]);
                break;
            case ::wolvrix::lib::dialect::grh::op::eq: output = slang::SVInt(operands[0] == operands[1]); break;
            case ::wolvrix::lib::dialect::grh::op::bitAnd: output = operands[0] & operands[1]; break;
            case ::wolvrix::lib::dialect::grh::op::combArrayUpdate: output = ::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(graph, operation, operands); break;
            default: throw std::runtime_error("unexpected CombArrayUpdate repair primitive");
            }
            output = output.resize(graph.valueWidth(value));
            output.setSigned(graph.valueSigned(value));
            active.erase(value);
            values.emplace(value, output);
            return output;
        };
        return evaluate(result);
    }

    int test_array_update_loop(bool dynamic, bool semantic, bool overwritten, bool trueLoop,
                               bool conditional = false)
    {
        using namespace wolvrix::lib::core;
        Design design;
        auto& graph = design.createGraph("array_update_loop");
        const auto enabled = makeConst(graph, "enabled", 1, "1'b1");
        const auto updateEnable = conditional ? makeValue(graph, "update_enable", 1) : enabled;
        if (conditional) graph.bindInputPort("update_enable", updateEnable);
        const auto zero = makeConst(graph, "zero", 1, "1'b0");
        const auto one = makeConst(graph, "one", 1, "1'b1");
        const auto dynamicIndex = makeValue(graph, "dynamic_index", 1);
        graph.bindInputPort("dynamic_index", dynamicIndex);
        const auto initial = makeConst(graph, "initial", 16, "16'h1234");
        graph.setValueShape(initial, std::vector<int64_t>{2, 2});
        const auto a = makeArrayValue(graph, "a", 4, {2, 2});
        const auto b = makeArrayValue(graph, "b", 4, {2, 2});
        const auto readA = makeValue(graph, "read_a", 4);
        const auto readB = makeValue(graph, "read_b", 4);
        const auto overwrittenData = makeValue(graph, "overwritten_data", 4);
        makeSliceStatic(graph, a, readA, trueLoop ? 0 : 8, trueLoop ? 3 : 11, "read_a_slice");
        makeSliceStatic(graph, b, readB, 12, 15, "read_b_slice");
        makeSliceStatic(graph, a, overwrittenData, 0, 3, "read_overwritten_data");
        const auto update = [&](ValueId result, const std::vector<::wolvrix::lib::dialect::grh::CombArrayUpdateEntry>& writes) {
            const auto value = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, initial, writes);
            const auto operation = graph.valueDef(value);
            graph.replaceImplementationResult(operation, 0, result);
            graph.eraseValue(value);
        };
        const std::array<ValueId, 2> targetA{zero, dynamic ? dynamicIndex : zero};
        const std::array<ValueId, 2> targetB{one, one};
        update(a, {{updateEnable, targetA, readB}});
        if (overwritten)
            update(b, {{enabled, targetB, overwrittenData}, {enabled, targetB, readA}});
        else update(b, {{enabled, targetB, readA}});
        graph.bindOutputPort("a", a);
        graph.bindOutputPort("b", b);
        const auto snapshot = semantic ? addSemanticNodes(graph) : SemanticSnapshot{};
        wolvrix::lib::core::StoreJson writer;
        wolvrix::lib::core::StoreOptions storeOptions;
        storeOptions.topOverrides = {graph.symbol()};
        storeOptions.emitDefUsers = true;
        storeOptions.emitSourceLocations = true;
        const auto beforeJson = trueLoop ? writer.storeToString(design, storeOptions) : std::optional<std::string>{};
        if (trueLoop && !beforeJson) return fail("Could not snapshot CombArrayUpdate true-loop preimage");
        const auto beforeConnections = trueLoop && semantic ?
            std::optional<::wolvrix::lib::transform::SemanticConnectionSnapshot>(::wolvrix::lib::transform::semanticConnections(graph)) : std::nullopt;
        CombLoopElimOptions options;
        options.failOnTrueLoop = trueLoop;
        if (semantic && !trueLoop)
            options.traceSemanticNodes = (std::filesystem::path(WOLF_SV_TEST_ARTIFACT_DIR) /
                (dynamic ? "comb-f30-dynamic-update.jsonl" : "comb-f30-static-update.jsonl")).string();
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>(options));
        PassDiagnostics diagnostics;
        const auto outcome = manager.run(design, diagnostics);
        if (trueLoop)
        {
            if (outcome.success || outcome.changed)
                return fail("CombArrayUpdate true element feedback was not rejected without mutation: dynamic=" +
                    std::to_string(dynamic) + "; success=" + std::to_string(outcome.success) +
                    "; changed=" + std::to_string(outcome.changed) +
                    "; errors=" + std::to_string(diagnostics.hasError()));
            const auto afterJson = writer.storeToString(design, storeOptions);
            if (!afterJson || beforeJson != afterJson)
                return fail("CombArrayUpdate true-loop rollback changed the complete Design JSON");
            if (beforeConnections)
            {
                if (const auto result = verifySemanticNodes(graph, snapshot)) return result;
                const auto afterConnections = ::wolvrix::lib::transform::semanticConnections(graph);
                if (beforeConnections->connections != afterConnections.connections ||
                    beforeConnections->complete != afterConnections.complete ||
                    beforeConnections->kindComplete != afterConnections.kindComplete)
                    return fail("CombArrayUpdate true-loop rollback changed native semantic connections");
            }
            return 0;
        }
        if (!outcome.success || diagnostics.hasError() || !outcome.changed)
            return fail("CombArrayUpdate disjoint element feedback was not repaired");
        for (const auto& message : diagnostics.messages())
            if (message.kind == PassDiagnosticKind::Warning)
                return fail("CombArrayUpdate false loop remained unresolved: " + message.message);
        if (semantic) if (const auto result = verifySemanticNodes(graph, snapshot)) return result;
        for (const auto operation : graph.operations())
            if (graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::shl || graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::lShr)
                return fail("CombArrayUpdate repair introduced a packed shift");
        try
        {
            for (const auto indexText : {"1'b0", "1'b1", "1'bx", "1'bz"})
                for (const auto enableText : {"1'b0", "1'b1", "1'bx", "1'bz"})
                {
                    const auto index = slang::SVInt::fromString(indexText);
                    const auto enable = slang::SVInt::fromString(conditional ? enableText : "1'b1");
                    const auto initialBits = slang::SVInt::fromString("16'h1234");
                    std::array<slang::SVInt, 3> expectedParts{initialBits.slice(15, 8),
                        initialBits.slice(7, 4), initialBits.slice(3, 0)};
                    for (int32_t leaf = 0; leaf < 2; ++leaf)
                    {
                        const auto match = static_cast<slang::logic_t>(enable) &
                            (dynamic ? index == slang::SVInt(1, static_cast<uint64_t>(leaf), false) :
                                       slang::logic_t(leaf == 0));
                        const auto low = leaf * 4;
                        expectedParts[2 - leaf] = slang::SVInt::conditional(slang::SVInt(match),
                            slang::SVInt::fromString("4'h2"), initialBits.slice(low + 3, low));
                    }
                    const auto expected = slang::SVInt::concat(expectedParts);
                    const auto actualA = evaluateCombArrayUpdateResult(graph, graph.outputPortValue("a"),
                        {{dynamicIndex, index}, {updateEnable, enable}});
                    const auto actualB = evaluateCombArrayUpdateResult(graph, graph.outputPortValue("b"),
                        {{dynamicIndex, index}, {updateEnable, enable}});
                    if (!exactlyEqual(actualA, expected) ||
                        !exactlyEqual(actualB, slang::SVInt::fromString("16'h2234")))
                        return fail("CombArrayUpdate repair changed ordered four-state update results: dynamic=" +
                            std::to_string(dynamic) + "; conditional=" + std::to_string(conditional) +
                            "; index=" + indexText + "; enable=" + enableText + "; a=" +
                            actualA.toString(slang::LiteralBase::Binary, true, 16) + "; expected-a=" +
                            expected.toString(slang::LiteralBase::Binary, true, 16) + "; b=" +
                            actualB.toString(slang::LiteralBase::Binary, true, 16));
                }
        }
        catch (const std::exception& error)
        {
            return fail(std::string("CombArrayUpdate repair evaluation failed: ") + error.what());
        }
        return verifyLoopFreeAndLegal(design, "array-update-false");
    }

    int test_array_update_dead_dependency(bool wholeOverwrite, bool disabled)
    {
        using namespace wolvrix::lib::core;
        Design design;
        auto& graph = design.createGraph("array_update_dead_dependency");
        const auto initial = makeConst(graph, "initial", 8, "8'h34");
        graph.setValueShape(initial, std::vector<int64_t>{2});
        const auto a = makeArrayValue(graph, "a", 4, {2});
        const auto b = wholeOverwrite ? makeArrayValue(graph, "b", 4, {2}) : makeValue(graph, "b", 4);
        const auto enable = makeConst(graph, "enable", 1, disabled ? "1'b0" : "1'b1");
        const auto index = makeConst(graph, "index", 128, "128'h10000000000000000");
        const std::array<ValueId, 1> target{index};
        const ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry write{enable, wholeOverwrite ? std::span<const ValueId>{} : target,
                                     wholeOverwrite ? initial : b};
        const auto temporary = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, wholeOverwrite ? b : initial,
                                                      std::span<const ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry>(&write, 1));
        graph.replaceImplementationResult(graph.valueDef(temporary), 0, a);
        graph.eraseValue(temporary);
        if (wholeOverwrite) makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, a, b, "feedback");
        else makeSliceStatic(graph, a, b, 0, 3, "feedback");
        graph.bindOutputPort("a", a);
        const auto snapshot = addSemanticNodes(graph);
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());
        PassDiagnostics diagnostics;
        const auto outcome = manager.run(design, diagnostics);
        if (!outcome.success || !outcome.changed || diagnostics.hasError())
            return fail("CombArrayUpdate dead base/data dependency was not removed");
        for (const auto& message : diagnostics.messages())
            if (message.kind == PassDiagnosticKind::Warning)
                return fail("CombArrayUpdate dead base/data dependency left a loop: " + message.message);
        if (const auto result = verifySemanticNodes(graph, snapshot)) return result;
        if (!exactlyEqual(evaluateCombArrayUpdateResult(graph, graph.outputPortValue("a"), {}),
                          slang::SVInt::fromString("8'h34")))
            return fail("CombArrayUpdate dead dependency repair changed its result");
        return verifyLoopFreeAndLegal(design, "array-update-dead-dependency");
    }

    // stage-05: arrays whose value-level SCC is bit-disjoint at element
    // granularity are false loops; constant grh.sliceArray indices participate
    // in the exact bit-range analysis.
    //
    //   r1    = b[1]            (grh.sliceArray const)
    //   xv    = r1 ^ in0        (a[0])
    //   a     = {a1in, xv}      (concat + assign, shape [2])
    //   r2    = a[0]            (grh.sliceArray const)
    //   yv    = r2 | in0        (b[0])
    //   b     = {b1in, yv}      (shape [2])
    //
    // Value cycle b -> r1 -> xv -> a -> r2 -> yv -> b, but element-wise
    // b[1] -> a[0] -> b[0] is acyclic (a[1]/b[1] come from outside).
    int test_array_false_loop_const_index_fixed(bool semantic = false)
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_array_const_false");

        const auto in0 = makeValue(graph, "in0", 8);
        const auto a1in = makeValue(graph, "a1in", 8);
        const auto b1in = makeValue(graph, "b1in", 8);
        graph.bindInputPort("in0", in0);
        graph.bindInputPort("a1in", a1in);
        graph.bindInputPort("b1in", b1in);
        const auto idx0 = makeConst(graph, "idx0", 32, "32'd0");
        const auto idx1 = makeConst(graph, "idx1", 32, "32'd1");

        const auto a = makeArrayValue(graph, "a", 8, {2});
        const auto b = makeArrayValue(graph, "b", 8, {2});
        const auto r1 = makeValue(graph, "r1", 8);
        const auto xv = makeValue(graph, "xv", 8);
        const auto aflat = makeValue(graph, "aflat", 16);
        const auto r2 = makeValue(graph, "r2", 8);
        const auto yv = makeValue(graph, "yv", 8);
        const auto bflat = makeValue(graph, "bflat", 16);

        makeSliceArray(graph, b, {idx1}, r1, "read_b1");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitXor, r1, in0, xv, "xor_r1");
        makeConcat(graph, "concat_a", {a1in, xv}, aflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, aflat, a, "assign_a");
        makeSliceArray(graph, a, {idx0}, r2, "read_a0");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitOr, r2, in0, yv, "or_r2");
        makeConcat(graph, "concat_b", {b1in, yv}, bflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, bflat, b, "assign_b");

        // External consumers keep using the array values (exercise the
        // shape-carrying reassembly view).
        const auto e0 = makeValue(graph, "e0", 8);
        const auto e1 = makeValue(graph, "e1", 8);
        const auto outv = makeValue(graph, "outv", 8);
        makeSliceArray(graph, a, {idx0}, e0, "ext_read_a0");
        makeSliceArray(graph, b, {idx1}, e1, "ext_read_b1");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitXor, e0, e1, outv, "xor_out");
        graph.bindOutputPort("out", outv);

        const auto snapshot = semantic ? addSemanticNodes(graph) : SemanticSnapshot{};
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during array const-index false-loop run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected array const-index false-loop case to succeed");
        }
        if (!res.changed)
        {
            return fail("Expected array const-index false-loop case to report changes");
        }
        bool foundResolvedInfo = false;
        for (const auto &msg : diags.messages())
        {
            if (msg.passName != "comb-loop-elim")
            {
                continue;
            }
            if (msg.kind == PassDiagnosticKind::Warning)
            {
                return fail("Expected array const-index false-loop case to avoid warnings: " + msg.message);
            }
            if (msg.kind == PassDiagnosticKind::Info &&
                msg.message.find("resolved false loops") != std::string::npos)
            {
                foundResolvedInfo = true;
            }
        }
        if (!foundResolvedInfo)
        {
            return fail("Expected array const-index false loop to be resolved");
        }
        if (semantic) if (const int result = verifySemanticNodes(graph, snapshot)) return result;
        return verifyLoopFreeAndLegal(design, "array-const-false");
    }

    int test_array_false_loop_const_index_retargeted(bool semantic = false, int32_t width = 8)
    {
        using wolvrix::lib::core::OperationKind;

        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_array_const_retarget");
        const auto in0 = makeValue(graph, "in0", width);
        const auto a1in = makeValue(graph, "a1in", width);
        const auto b1in = makeValue(graph, "b1in", width);
        graph.bindInputPort("in0", in0);
        graph.bindInputPort("a1in", a1in);
        graph.bindInputPort("b1in", b1in);
        const auto idx0 = makeConst(graph, "idx0", 32, "32'd0");
        const auto idx1 = makeConst(graph, "idx1", 32, "32'd1");

        const auto a = makeArrayValue(graph, "a", width, {2});
        const auto b = makeArrayValue(graph, "b", width, {2});
        const auto aflat = makeArrayValue(graph, "aflat", width, {2});
        const auto bflat = makeArrayValue(graph, "bflat", width, {2});
        const auto r1 = makeValue(graph, "r1", width);
        const auto xv = makeValue(graph, "xv", width);
        const auto r2 = makeValue(graph, "r2", width);
        const auto yv = makeValue(graph, "yv", width);

        const auto readB = makeSliceArray(graph, b, {idx1}, r1, "read_b1");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitXor, r1, in0, xv, "xor_r1");
        makeConcat(graph, "concat_a", {a1in, xv}, aflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, aflat, a, "assign_a");
        const auto readA = makeSliceArray(graph, a, {idx0}, r2, "read_a0");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitOr, r2, in0, yv, "or_r2");
        makeConcat(graph, "concat_b", {b1in, yv}, bflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, bflat, b, "assign_b");
        graph.bindOutputPort("out", yv);

        const auto snapshot = semantic ? addSemanticNodes(graph) : SemanticSnapshot{};
        if (semantic) {
            graph.addSemanticBoundaryUse({
                graph.valueSemanticIds(b).front(), graph.valueSemanticIds(r1).front(), b, readB, 0, "data"});
            graph.addSemanticBoundaryUse({
                graph.valueSemanticIds(a).front(), graph.valueSemanticIds(r2).front(), a, readA, 0, "data"});
        }
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());
        PassDiagnostics diags;
        const PassManagerResult res = manager.run(design, diags);
        if (!res.success || diags.hasError() || !res.changed)
        {
            return fail("Expected shaped const-index false loop to be retargeted");
        }
        if (graph.opKind(readB) != ::wolvrix::lib::dialect::grh::op::assign ||
            graph.opKind(readA) != ::wolvrix::lib::dialect::grh::op::assign ||
            graph.opOperands(readB)[0] != b1in ||
            graph.opOperands(readA)[0] != xv)
        {
            return fail("Expected array reads to select their concat operands");
        }
        const bool keepNamedReads = semantic && width == 1;
        for (const auto read : {readB, readA}) {
            if (static_cast<bool>(graph.opAttrRange(read).find("firrtl.retargetedArrayReadOffset")) != keepNamedReads)
                return fail("Only named one-bit array reads should carry their original offset");
        }
        if (semantic) if (const int result = verifySemanticNodes(graph, snapshot)) return result;
        return verifyLoopFreeAndLegal(design, "array-const-retarget");
    }

    int test_array_false_loop_selected_operand_feedback(bool semantic = false)
    {
        using wolvrix::lib::core::OperationKind;

        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_array_selected_feedback");
        const auto feedbackWidth = semantic ? 1 : 4;
        const auto inHigh = makeValue(graph, "in_high", 8 - feedbackWidth);
        const auto inLow = makeValue(graph, "in_low", 8);
        graph.bindInputPort("in_high", inHigh);
        graph.bindInputPort("in_low", inLow);
        const auto idx1 = makeConst(graph, "idx1", 32, "32'd1");
        const auto base = makeArrayValue(graph, "base", 8, {2});
        const auto selected = makeValue(graph, "selected", 8);
        const auto readResult = makeValue(graph, "read_result", 8);
        const auto feedback = makeValue(graph, "feedback", feedbackWidth);

        const auto read = makeSliceArray(graph, base, {idx1}, readResult, "read1");
        const auto projection = makeSliceStatic(graph, readResult, feedback, 8 - feedbackWidth, 7, "feedback_high");
        makeConcat(graph, "selected_concat", {inHigh, feedback}, selected);
        makeConcat(graph, "array_concat", {selected, inLow}, base);
        graph.bindOutputPort("out", readResult);

        if (semantic) addSemanticNodes(graph);
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());
        PassDiagnostics diags;
        const PassManagerResult res = manager.run(design, diags);
        if (!res.success || diags.hasError() || !res.changed)
        {
            return fail("Expected selected-operand feedback false loop to be resolved");
        }
        if (graph.opKind(read) != ::wolvrix::lib::dialect::grh::op::assign ||
            graph.opOperands(read)[0] != selected)
        {
            return fail("Expected array selection to reach its concat operand");
        }
        if (semantic && (graph.opKind(projection) != ::wolvrix::lib::dialect::grh::op::sliceStatic ||
                         !graph.validateSemanticTree().empty()))
        {
            return fail("Preserve the original bit projection in the repaired semantic graph");
        }
        return verifyLoopFreeAndLegal(design, "array-selected-feedback");
    }

    int test_array_false_loop_flat_alias_fallback()
    {
        using wolvrix::lib::core::OperationKind;

        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_array_flat_alias");
        const auto inHigh = makeValue(graph, "in_high", 4);
        const auto inLow = makeValue(graph, "in_low", 8);
        graph.bindInputPort("in_high", inHigh);
        graph.bindInputPort("in_low", inLow);
        const auto idx1 = makeConst(graph, "idx1", 32, "32'd1");
        const auto base = makeArrayValue(graph, "base", 8, {2});
        const auto flat = makeValue(graph, "flat", 16);
        const auto selected = makeValue(graph, "selected", 8);
        const auto readResult = makeValue(graph, "read_result", 8);
        const auto feedback = makeValue(graph, "feedback", 4);

        const auto read = makeSliceArray(graph, base, {idx1}, readResult, "read1");
        makeSliceStatic(graph, readResult, feedback, 4, 7, "feedback_high");
        makeConcat(graph, "selected_concat", {inHigh, feedback}, selected);
        makeConcat(graph, "array_concat", {selected, inLow}, flat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, flat, base, "array_alias");
        graph.bindOutputPort("out", readResult);

        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());
        PassDiagnostics diags;
        const PassManagerResult res = manager.run(design, diags);
        if (!res.success || diags.hasError() || !res.changed ||
            graph.opKind(read) == ::wolvrix::lib::dialect::grh::op::sliceArray)
        {
            return fail("Expected flat array alias false loop to select a static range");
        }
        return verifyLoopFreeAndLegal(design, "array-flat-alias");
    }

    // stage-05: a dynamic-index grh.sliceArray inside a loop keeps its result as
    // one whole fragment and reads the reassembled base view; when no fragment
    // of the base depends on the read result, the loop is fixed.
    //
    //   r1 = b[idx]   (dynamic)
    //   xv = r1 ^ in0           (a[0])
    //   a  = {a1in, xv}
    //   r2 = a[1]             (const grh.sliceArray, = a1in, outside the cycle)
    //   yv = r2 | in0           (b[0])
    //   b  = {b1in, yv}
    //
    // The back-edge uses a constant grh.sliceArray (not grh.sliceStatic) so the
    // slice-retarget fast path cannot dissolve the loop and the generic split
    // path is exercised.
    int test_array_false_loop_dynamic_index_fixed(bool semantic = false)
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_array_dyn_false");

        const auto in0 = makeValue(graph, "in0", 8);
        const auto a1in = makeValue(graph, "a1in", 8);
        const auto b1in = makeValue(graph, "b1in", 8);
        const auto idx = makeValue(graph, "idx", 1);
        graph.bindInputPort("in0", in0);
        graph.bindInputPort("a1in", a1in);
        graph.bindInputPort("b1in", b1in);
        graph.bindInputPort("idx", idx);
        const auto idx1 = makeConst(graph, "idx1", 32, "32'd1");

        const auto a = makeArrayValue(graph, "a", 8, {2});
        const auto b = makeArrayValue(graph, "b", 8, {2});
        const auto r1 = makeValue(graph, "r1", 8);
        const auto xv = makeValue(graph, "xv", 8);
        const auto aflat = makeValue(graph, "aflat", 16);
        const auto s2 = makeValue(graph, "s2", 8);
        const auto yv = makeValue(graph, "yv", 8);
        const auto bflat = makeValue(graph, "bflat", 16);

        makeSliceArray(graph, b, {idx}, r1, "read_b_dyn");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitXor, r1, in0, xv, "xor_r1");
        makeConcat(graph, "concat_a", {a1in, xv}, aflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, aflat, a, "assign_a");
        makeSliceArray(graph, a, {idx1}, s2, "read_a1");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitOr, s2, in0, yv, "or_s2");
        makeConcat(graph, "concat_b", {b1in, yv}, bflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, bflat, b, "assign_b");

        const auto e0 = makeValue(graph, "e0", 8);
        const auto outv = makeValue(graph, "outv", 8);
        makeSliceArray(graph, a, {idx}, e0, "ext_read_a_dyn");
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, e0, outv, "assign_out");
        graph.bindOutputPort("out", outv);

        const auto snapshot = semantic ? addSemanticNodes(graph) : SemanticSnapshot{};
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during array dynamic-index false-loop run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected array dynamic-index false-loop case to succeed");
        }
        if (!res.changed)
        {
            return fail("Expected array dynamic-index false-loop case to report changes");
        }
        bool foundResolvedInfo = false;
        bool foundDynStat = false;
        for (const auto &msg : diags.messages())
        {
            if (msg.passName != "comb-loop-elim")
            {
                continue;
            }
            if (msg.kind == PassDiagnosticKind::Warning)
            {
                return fail("Expected array dynamic-index false-loop case to avoid warnings: " + msg.message);
            }
            if (msg.kind == PassDiagnosticKind::Info &&
                msg.message.find("resolved false loops") != std::string::npos)
            {
                foundResolvedInfo = true;
            }
            if (msg.kind == PassDiagnosticKind::Info &&
                msg.message.find("dyn-array=1") != std::string::npos)
            {
                foundDynStat = true;
            }
        }
        if (!foundResolvedInfo)
        {
            return fail("Expected array dynamic-index false loop to be resolved");
        }
        if (!foundDynStat)
        {
            return fail("Expected dyn-array=1 in the comb-loop-elim summary");
        }
        if (semantic) if (const int result = verifySemanticNodes(graph, snapshot)) return result;
        return verifyLoopFreeAndLegal(design, "array-dyn-false");
    }

    // stage-05: a dynamic read whose result feeds back into the base array is
    // a real (undecidable) loop: reported with the dynamic-array-read note and
    // never silently eliminated.
    //
    //   r1 = b[idx]   (dynamic)
    //   xv = r1 ^ in0           (a[0])
    //   a  = {a1in, xv}
    //   s2 = a[7:0]             (= xv, real feedback when idx == 0)
    //   yv = s2 | in0           (b[0])
    //   b  = {b1in, yv}
    int test_array_true_loop_dynamic_index_reported()
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_array_dyn_true");

        const auto in0 = makeValue(graph, "in0", 8);
        const auto a1in = makeValue(graph, "a1in", 8);
        const auto b1in = makeValue(graph, "b1in", 8);
        const auto idx = makeValue(graph, "idx", 1);
        graph.bindInputPort("in0", in0);
        graph.bindInputPort("a1in", a1in);
        graph.bindInputPort("b1in", b1in);
        graph.bindInputPort("idx", idx);

        const auto a = makeArrayValue(graph, "a", 8, {2});
        const auto b = makeArrayValue(graph, "b", 8, {2});
        const auto r1 = makeValue(graph, "r1", 8);
        const auto xv = makeValue(graph, "xv", 8);
        const auto aflat = makeValue(graph, "aflat", 16);
        const auto s2 = makeValue(graph, "s2", 8);
        const auto yv = makeValue(graph, "yv", 8);
        const auto bflat = makeValue(graph, "bflat", 16);

        makeSliceArray(graph, b, {idx}, r1, "read_b_dyn");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitXor, r1, in0, xv, "xor_r1");
        makeConcat(graph, "concat_a", {a1in, xv}, aflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, aflat, a, "assign_a");
        makeSliceStatic(graph, a, s2, 0, 7, "read_a0");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitOr, s2, in0, yv, "or_s2");
        makeConcat(graph, "concat_b", {b1in, yv}, bflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, bflat, b, "assign_b");

        const auto e0 = makeValue(graph, "e0", 8);
        makeSliceArray(graph, a, {idx}, e0, "ext_read_a_dyn");

        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during array dynamic true-loop run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected array dynamic true-loop case to succeed (warning expected)");
        }
        bool foundWarning = false;
        bool foundDynNote = false;
        for (const auto &msg : diags.messages())
        {
            if (msg.passName != "comb-loop-elim" || msg.kind != PassDiagnosticKind::Warning)
            {
                continue;
            }
            if (msg.message.find("comb loop detected") != std::string::npos)
            {
                foundWarning = true;
                if (msg.message.find("dynamic-array-read") != std::string::npos)
                {
                    foundDynNote = true;
                }
            }
        }
        if (!foundWarning)
        {
            return fail("Expected a comb-loop warning for the dynamic true loop");
        }
        if (!foundDynNote)
        {
            return fail("Expected the dynamic-array-read note in the true-loop warning");
        }

        // The graph must stay verifier-clean even though a warning remains.
        PassManager grhVerifyManager;
        grhVerifyManager.addPass(std::make_unique<wolvrix::lib::transform::GrhVerifyPass>());
        PassDiagnostics verifyDiags;
        try
        {
            const PassManagerResult verifyRes = grhVerifyManager.run(design, verifyDiags);
            if (!verifyRes.success || verifyDiags.hasError())
            {
                return fail("grh.verify failed after the dynamic true-loop run");
            }
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during grh.verify: ") + ex.what());
        }
        return 0;
    }

    // Loops whose fragmentation would exceed maxFragmentsPerValue are left
    // intact and reported unresolved.
    int test_fragment_cap_blocks_split(bool semantic = false)
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_fragment_cap");
        const auto mask = makeValue(graph, "mask", 6);
        const auto ext = makeValue(graph, "ext", 4);
        graph.bindInputPort("mask", mask);
        graph.bindInputPort("ext", ext);
        const auto y = makeValue(graph, "y", 6);
        const auto x = makeValue(graph, "x", 6);
        const auto mid = makeValue(graph, "mid", 2);
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitXor, y, mask, x, "xor_y_mask");
        makeSliceStatic(graph, x, mid, 1, 2, "slice_x_mid");
        makeConcat(graph, "concat_y", {mid, ext}, y);

        const auto snapshot = semantic ? addSemanticNodes(graph) : SemanticSnapshot{};
        const auto stamp = DesignStamp::capture(graph);
        CombLoopElimOptions options;
        options.maxFragmentsPerValue = 1;
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>(options));

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during fragment-cap run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected fragment-cap case to succeed (warning expected)");
        }
        if (res.changed)
        {
            return fail("Expected the capped split to leave the graph unchanged");
        }
        bool foundWarning = false;
        for (const auto &msg : diags.messages())
        {
            if (msg.passName == "comb-loop-elim" && msg.kind == PassDiagnosticKind::Warning &&
                msg.message.find("comb loop detected") != std::string::npos)
            {
                foundWarning = true;
            }
        }
        if (!foundWarning)
        {
            return fail("Expected the capped loop to be reported as unresolved");
        }
        if (!stamp.matches(graph)) return fail("A rejected fragmented repair changed the graph");
        return semantic ? verifySemanticNodes(graph, snapshot) : 0;
    }

    // stage-05: with enableArrayFragmentation=false the pass keeps the legacy
    // behavior (grh.sliceArray aborts the bit-range analysis as incomplete).
    int test_array_fragmentation_disabled()
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_array_off");

        const auto in0 = makeValue(graph, "in0", 8);
        const auto a1in = makeValue(graph, "a1in", 8);
        const auto b1in = makeValue(graph, "b1in", 8);
        graph.bindInputPort("in0", in0);
        graph.bindInputPort("a1in", a1in);
        graph.bindInputPort("b1in", b1in);
        const auto idx0 = makeConst(graph, "idx0", 32, "32'd0");
        const auto idx1 = makeConst(graph, "idx1", 32, "32'd1");

        const auto a = makeArrayValue(graph, "a", 8, {2});
        const auto b = makeArrayValue(graph, "b", 8, {2});
        const auto r1 = makeValue(graph, "r1", 8);
        const auto xv = makeValue(graph, "xv", 8);
        const auto aflat = makeValue(graph, "aflat", 16);
        const auto r2 = makeValue(graph, "r2", 8);
        const auto yv = makeValue(graph, "yv", 8);
        const auto bflat = makeValue(graph, "bflat", 16);

        makeSliceArray(graph, b, {idx1}, r1, "read_b1");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitXor, r1, in0, xv, "xor_r1");
        makeConcat(graph, "concat_a", {a1in, xv}, aflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, aflat, a, "assign_a");
        makeSliceArray(graph, a, {idx0}, r2, "read_a0");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitOr, r2, in0, yv, "or_r2");
        makeConcat(graph, "concat_b", {b1in, yv}, bflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, bflat, b, "assign_b");

        CombLoopElimOptions options;
        options.enableArrayFragmentation = false;
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>(options));

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during disabled-fragmentation run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected disabled-fragmentation case to succeed (warning expected)");
        }
        if (res.changed)
        {
            return fail("Expected no changes when array fragmentation is disabled");
        }
        bool foundIncomplete = false;
        for (const auto &msg : diags.messages())
        {
            if (msg.passName == "comb-loop-elim" && msg.kind == PassDiagnosticKind::Warning &&
                msg.message.find("analysis=incomplete") != std::string::npos)
            {
                foundIncomplete = true;
            }
        }
        if (!foundIncomplete)
        {
            return fail("Expected the legacy analysis=incomplete warning when disabled");
        }
        return 0;
    }

    // stage-05: a real element-level cycle through constant indices (a[0] and
    // b[0] genuinely feed each other) must remain reported; splitting is
    // equivalence-preserving and the residual loop re-appears as a warning.
    int test_array_true_loop_const_index_reported()
    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g_array_const_true");

        const auto in0 = makeValue(graph, "in0", 8);
        const auto a1in = makeValue(graph, "a1in", 8);
        const auto b1in = makeValue(graph, "b1in", 8);
        graph.bindInputPort("in0", in0);
        graph.bindInputPort("a1in", a1in);
        graph.bindInputPort("b1in", b1in);
        const auto idx0 = makeConst(graph, "idx0", 32, "32'd0");

        const auto a = makeArrayValue(graph, "a", 8, {2});
        const auto b = makeArrayValue(graph, "b", 8, {2});
        const auto r1 = makeValue(graph, "r1", 8);
        const auto xv = makeValue(graph, "xv", 8);
        const auto aflat = makeValue(graph, "aflat", 16);
        const auto r2 = makeValue(graph, "r2", 8);
        const auto yv = makeValue(graph, "yv", 8);
        const auto bflat = makeValue(graph, "bflat", 16);

        makeSliceArray(graph, b, {idx0}, r1, "read_b0");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitXor, r1, in0, xv, "xor_r1");
        makeConcat(graph, "concat_a", {a1in, xv}, aflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, aflat, a, "assign_a");
        makeSliceArray(graph, a, {idx0}, r2, "read_a0");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitOr, r2, in0, yv, "or_r2");
        makeConcat(graph, "concat_b", {b1in, yv}, bflat);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::assign, bflat, b, "assign_b");

        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during array const-index true-loop run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected array const-index true-loop case to succeed (warning expected)");
        }
        bool foundWarning = false;
        for (const auto &msg : diags.messages())
        {
            if (msg.passName == "comb-loop-elim" && msg.kind == PassDiagnosticKind::Warning &&
                msg.message.find("comb loop detected") != std::string::npos)
            {
                foundWarning = true;
            }
        }
        if (!foundWarning)
        {
            return fail("Expected a comb-loop warning for the const-index true loop");
        }

        PassManager grhVerifyManager;
        grhVerifyManager.addPass(std::make_unique<wolvrix::lib::transform::GrhVerifyPass>());
        PassDiagnostics verifyDiags;
        try
        {
            const PassManagerResult verifyRes = grhVerifyManager.run(design, verifyDiags);
            if (!verifyRes.success || verifyDiags.hasError())
            {
                return fail("grh.verify failed after the const-index true-loop run");
            }
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during grh.verify: ") + ex.what());
        }
        return 0;
    }

    int test_instance_boundary(bool crossModuleLoop)
    {
        using namespace wolvrix::lib::core;
        Design design;
        auto &child = design.createGraph("child");
        const auto enq = makeValue(child, "enq", 1);
        const auto ready = makeValue(child, "ready", 1);
        const auto echo = makeValue(child, "echo", 1);
        child.bindInputPort("enq", enq);
        child.bindOutputPort("ready", ready);
        child.bindOutputPort("echo", echo);
        const auto readySource = crossModuleLoop ? enq : makeConst(child, "one", 1, "1'b1");
        makeUnaryOp(child, ::wolvrix::lib::dialect::grh::op::assign, readySource, ready, "drive_ready");
        makeUnaryOp(child, ::wolvrix::lib::dialect::grh::op::assign, enq, echo, "drive_echo");

        auto &top = design.createGraph("top");
        design.markAsTop("top");
        const auto feedback = makeValue(top, "feedback", 1);
        const auto observed = makeValue(top, "observed", 1);
        top.bindOutputPort("ready", feedback);
        top.bindOutputPort("echo", observed);
        const auto instance = top.createOperation(::wolvrix::lib::dialect::grh::op::instance, top.internSymbol("child_op"));
        top.addOperand(instance, feedback);
        top.addResult(instance, feedback);
        top.addResult(instance, observed);
        top.setAttr(instance, "moduleName", std::string("child"));
        top.setAttr(instance, "instanceName", std::string("u_child"));
        top.setAttr(instance, "inputPortName", std::vector<std::string>{"enq"});
        top.setAttr(instance, "outputPortName", std::vector<std::string>{"ready", "echo"});

        CombLoopElimOptions options;
        options.failOnTrueLoop = true;
        PassManager conservative;
        conservative.addPass(std::make_unique<CombLoopElimPass>(options));
        PassDiagnostics conservativeDiags;
        if (conservative.run(design, conservativeDiags).success)
        {
            return fail("Default loop analysis silently ignored instance dependencies");
        }

        options.treatInstancesAsBoundary = true;
        PassManager local;
        local.addPass(std::make_unique<CombLoopElimPass>(options));
        local.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics localDiags;
        if (!local.run(design, localDiags).success || localDiags.hasError())
        {
            for (const auto &message : localDiags.messages()) std::cerr << message.message << '\n';
            return fail("Module-local analysis traversed an instance boundary");
        }

        options.treatInstancesAsBoundary = false;
        PassManager flattened;
        flattened.addPass(std::make_unique<HierFlattenPass>());
        flattened.addPass(std::make_unique<CombLoopElimPass>(options));
        PassDiagnostics flatDiags;
        const bool success = flattened.run(design, flatDiags).success;
        if (success == crossModuleLoop)
        {
            return fail("Flattened loop analysis did not distinguish true feedback from an independent ready output");
        }
        if (!crossModuleLoop)
        {
            return verifyLoopFreeAndLegal(design, "instance-ready");
        }
        return 0;
    }

    int test_instance_boundary_keeps_local_loop()
    {
        using namespace wolvrix::lib::core;
        Design design;
        auto &graph = design.createGraph("local_loop");
        const auto value = makeValue(graph, "value", 1);
        makeUnaryOp(graph, ::wolvrix::lib::dialect::grh::op::bitNot, value, value, "invert");
        CombLoopElimOptions options;
        options.failOnTrueLoop = true;
        options.treatInstancesAsBoundary = true;
        PassManager manager;
        manager.addPass(std::make_unique<CombLoopElimPass>(options));
        PassDiagnostics diags;
        if (manager.run(design, diags).success)
        {
            return fail("Instance boundary mode ignored a module-local true loop");
        }
        return 0;
    }

} // namespace

int main()
{
    if (const auto rc = test_sparse_dependency_graphs()) return rc;
    if (const auto rc = test_fix_iteration_limit(0, false)) return rc;
    if (const auto rc = test_fix_iteration_limit(0, true)) return rc;
    if (const auto rc = test_fix_iteration_limit(1, false)) return rc;
    if (const auto rc = test_fix_iteration_limit(1, true)) return rc;
    if (const auto rc = test_fix_iteration_limit(1, false, false)) return rc;
    if (const auto rc = test_array_update_loop(false, true, true, false)) return rc;
    if (const auto rc = test_array_update_loop(true, true, true, false)) return rc;
    if (const auto rc = test_array_update_loop(false, true, true, false, true)) return rc;
    if (const auto rc = test_array_update_loop(true, true, true, false, true)) return rc;
    if (const auto rc = test_array_update_loop(false, false, false, true)) return rc;
    if (const auto rc = test_array_update_loop(true, false, false, true)) return rc;
    if (const auto rc = test_array_update_loop(false, true, true, true)) return rc;
    if (const auto rc = test_array_update_loop(true, true, true, true)) return rc;
    if (const auto rc = test_array_update_dead_dependency(true, false)) return rc;
    if (const auto rc = test_array_update_dead_dependency(false, false)) return rc;
    if (const auto rc = test_array_update_dead_dependency(false, true)) return rc;
    if (int rc = test_graph_selection(); rc != 0) return rc;
    if (int rc = test_instance_boundary(false); rc != 0) return rc;
    if (int rc = test_instance_boundary(true); rc != 0) return rc;
    if (int rc = test_instance_boundary_keeps_local_loop(); rc != 0) return rc;
    if (int rc = test_semantic_loop_split(); rc != 0) return rc;
    if (int rc = test_semantic_loop_split(true); rc != 0) return rc;
    if (int rc = test_semantic_acyclic_identity(); rc != 0) return rc;
    if (int rc = test_false_loop_fixed(false, true); rc != 0) return rc;
    if (int rc = test_false_loop_fixed(true, true); rc != 0) return rc;
    if (int rc = test_array_false_loop_const_index_fixed(true); rc != 0) return rc;
    if (int rc = test_array_false_loop_const_index_retargeted(true); rc != 0) return rc;
    if (int rc = test_array_false_loop_const_index_retargeted(true, 1); rc != 0) return rc;
    if (int rc = test_array_false_loop_selected_operand_feedback(true); rc != 0) return rc;
    if (int rc = test_array_false_loop_dynamic_index_fixed(true); rc != 0) return rc;
    if (int rc = test_fragment_cap_blocks_split(true); rc != 0) return rc;
    if (int rc = test_false_loop_fixed(true); rc != 0) return rc;
    if (int rc = test_false_loop_fixed(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_true_loop_reported(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_false_loop_dynamic_slice_nested_offset(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_false_loop_dynamic_slice_retargeted(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_false_loop_bitwise_partition_propagation(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_false_loop_compare_split(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_false_loop_replicate_split(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_false_loop_reduce_split(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_array_false_loop_const_index_fixed(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_array_false_loop_const_index_retargeted(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_array_false_loop_selected_operand_feedback(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_array_false_loop_flat_alias_fallback(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_array_false_loop_dynamic_index_fixed(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_array_true_loop_dynamic_index_reported(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_fragment_cap_blocks_split(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_array_fragmentation_disabled(); rc != 0)
    {
        return rc;
    }
    if (int rc = test_array_true_loop_const_index_reported(); rc != 0)
    {
        return rc;
    }
    return 0;
}
