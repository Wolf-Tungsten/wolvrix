#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "core/op_definition.hpp"
#include "core/transform.hpp"
#include "transform/demo_stats.hpp"
#include "ingest/node_attributes.hpp"

#include <iostream>
#include <string>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::core;

namespace
{
    constexpr auto foreignKind = static_cast<wolvrix::lib::core::OperationKind>(0x70000);


    int fail(const std::string &message)
    {
        std::cerr << "[transform-tests] " << message << '\n';
        return 1;
    }

    struct PassRecord
    {
        bool ran = false;
        PassVerbosity verbosity = PassVerbosity::Error;
    };

    class RecordingPass : public Pass
    {
    public:
        RecordingPass(std::string id, PassRecord &record, std::vector<std::string> &order)
            : Pass(std::move(id), "recording"), record_(record), order_(order)
        {
        }

        PassResult run() override
        {
            record_.ran = true;
            record_.verbosity = verbosity();
            order_.push_back(id());
            if (emitDiagError)
            {
                diags().error(id(), "diagnostic failure");
            }
            return PassResult{changedOnRun, failOnRun, {}};
        }

        bool changedOnRun = false;
        bool failOnRun = false;
        bool emitDiagError = false;

    private:
        PassRecord &record_;
        std::vector<std::string> &order_;
    };

    class SessionCheckEmpty : public Pass
    {
    public:
        SessionCheckEmpty(std::string id, bool &reuseFlag)
            : Pass(std::move(id), "session-check"), reuseFlag_(reuseFlag)
        {
        }

        PassResult run() override
        {
            if (hasSessionValue("count"))
            {
                reuseFlag_ = true;
                diags().error(id(), "session value was not cleared between runs");
                return PassResult{false, true, {}};
            }
            return {};
        }

    private:
        bool &reuseFlag_;
    };

    class SessionWriter : public Pass
    {
    public:
        SessionWriter(std::string id, int value)
            : Pass(std::move(id), "session-writer"), value_(value)
        {
        }

        PassResult run() override
        {
            setSessionValue("count", value_);
            return {};
        }

    private:
        int value_;
    };

    class SessionReader : public Pass
    {
    public:
        SessionReader(std::string id, int expected)
            : Pass(std::move(id), "session-reader"), expected_(expected)
        {
        }

        PassResult run() override
        {
            const int *value = getSessionValue<int>("count");
            if (value == nullptr || *value != expected_)
            {
                diags().error(id(), "session value missing or mismatched");
                return PassResult{false, true, {}};
            }
            return {};
        }

    private:
        int expected_;
    };

    class LocatedEmitter : public Pass
    {
    public:
        LocatedEmitter() : Pass("located", "located") {}
        PassResult run() override
        {
            for (const auto& name : design().graphOrder()) {
                const auto& graph = *design().findGraph(name);
                for (const auto op : graph.operations()) warning(graph, graph.getOperation(op), "located warning");
            }
            return {};
        }
    };

    class VerbosityEmitter : public Pass
    {
    public:
        VerbosityEmitter() : Pass("verbosity-emitter", "verbosity-emitter") {}

        PassResult run() override
        {
            debug("debug message");
            info("info message");
            warning("warn message");
            return {};
        }
    };

    class LocalSequence : public Pass
    {
    public:
        LocalSequence(std::string stage, std::string rejected = {})
            : Pass(stage, stage), rejected_(std::move(rejected)) {}
        std::unique_ptr<Pass> cloneGraphKernel() const override {
            return std::make_unique<LocalSequence>(id(), rejected_);
        }
        bool allowsFusedGraphPipeline() const noexcept override { return true; }
        std::string validateInput(const wolvrix::lib::core::Graph& graph) const override {
            for (const auto operation : graph.operations())
                if (graph.opKind(operation) == foreignKind) return "Unsupported test operation";
            return {};
        }
        PassResult run() override {
            PassResult result;
            for (auto* graph : graphs()) {
                if (id() == "noop" || (id() == "only-a" && graph->symbol() != "a")) continue;
                const auto old = graph->metadata("sequence");
                const auto previous = old ? std::get<std::string>(*old) : std::string{};
                graph->setMetadata("sequence", previous + id());
                diags().warning(id(), previous, std::string(graph->symbol()));
                result.changed = true;
                if (graph->symbol() == rejected_) {
                    diags().error(id(), "rejected graph", rejected_);
                    result.failed = true;
                }
            }
            return result;
        }
    private:
        std::string rejected_;
    };

} // namespace

int main()
{
    wolvrix::lib::core::Design design;
    design.createGraph("top");

    // Final compaction remains an explicit API choice. The legacy flatten
    // receipt option alone must not compact a graph or renumber sparse IDs.
    for (const bool compactAtEnd : {false, true}) for (const bool prepare : {false, true}) {
        ::wolvrix::lib::core::Design fixture;
        auto& graph = fixture.createGraph("source");
        const auto hole = graph.createValue(graph.internSymbol("hole"), 8, false);
        const auto z = graph.createValue(graph.internSymbol("z"), 8, false);
        const auto a = graph.createValue(graph.internSymbol("a"), 8, false);
        const auto y = graph.createValue(graph.internSymbol("y"), 8, false);
        const auto dead = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant, graph.internSymbol("dead"));
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot, graph.internSymbol("not"));
        graph.addOperand(op, z); graph.addResult(op, y);
        graph.bindInputPort("z", z); graph.bindInputPort("a", a); graph.bindOutputPort("y", y);
        if (!graph.eraseValue(hole) || !graph.eraseOp(dead)) return fail("explicit compaction fixture lost holes");
        PassManager manager;
        manager.options().graphThreads = 2;
        manager.options().prepareFlattenSources = prepare;
        manager.addPass(std::make_unique<LocalSequence>("noop"));
        PassDiagnostics diagnostics;
        if (!manager.runGraphPipeline(fixture, diagnostics, compactAtEnd).success)
            return fail("explicit compaction fixture failed its unchanged kernel");
        if (graph.frozen() != compactAtEnd ||
            graph.consumePreparedFlattenFreeze() != (compactAtEnd && prepare) || graph.consumePreparedFlattenFreeze())
            return fail("explicit final compaction/one-shot receipt contract changed");
        if (compactAtEnd) {
            if (graph.findValue("z").index != 1 || graph.findOperation("not").index != 1 ||
                graph.inputPorts().front().name != "a")
                return fail("explicit final compaction did not preserve its remap/port-sort behavior");
        } else if (graph.findValue("z") != z || graph.findValue("a") != a || graph.findValue("y") != y ||
                   graph.findOperation("not") != op || graph.inputPorts().front().name != "z") {
            return fail("receipt opt-in compacted a graph without compactAtEnd");
        }
    }

    // A change in one graph refreshes the census of every graph. An entirely
    // unchanged stage must leave missing/stale census metadata untouched.
    for (const auto stage : {"only-a", "noop"}) {
        wolvrix::lib::core::Design serial;
        for (const auto name : {"a", "untouched"}) {
            auto& graph = serial.createGraph(name);
            wolvrix::lib::ingest::node::establishInventory(graph);
            if (std::string_view(name) == "a") graph.setMetadata("firrtl.nodeRetention", std::string("stale"));
        }
        auto parallel = serial.clone();
        PassManager old, fused;
        wolvrix::lib::ingest::node::configureRetention(old.options());
        wolvrix::lib::ingest::node::configureRetention(fused.options());
        old.addPass(std::make_unique<LocalSequence>(stage));
        fused.addPass(std::make_unique<LocalSequence>(stage));
        fused.options().graphThreads = 4;
        PassDiagnostics expected, actual;
        const auto original = old.run(serial, expected);
        const auto updated = fused.runGraphPipeline(parallel, actual, true);
        if (original.success != updated.success || original.changed != updated.changed)
            return fail("Retention changed the pass result");
        for (const auto& name : serial.graphOrder())
            if (serial.findGraph(name)->metadata("firrtl.nodeRetention") != parallel.findGraph(name)->metadata("firrtl.nodeRetention"))
                return fail("Global changed boundary did not preserve unchanged graph retention");
        for (const auto& [name, graph] : parallel.graphs())
            if (!graph->frozen()) return fail("Retention publication invalidated final compaction");
    }

    for (const bool unsupported : {false, true}) {
        wolvrix::lib::core::Design serial;
        serial.createGraph("a"); serial.createGraph("b");
        if (unsupported) serial.findGraph("b")->createOperation(foreignKind);
        auto parallel = serial.clone();
        PassManager old, fused;
        old.options().stopOnError = false;
        fused.options().stopOnError = false; fused.options().graphThreads = 4;
        for (const auto stage : {"one", "two"}) {
            old.addPass(std::make_unique<LocalSequence>(stage, "a"));
            fused.addPass(std::make_unique<LocalSequence>(stage, "a"));
        }
        PassDiagnostics expected, actual;
        const auto baseline = old.run(serial, expected);
        const auto updated = fused.runGraphPipeline(parallel, actual);
        if (baseline.success != updated.success || baseline.changed != updated.changed ||
            expected.messages().size() != actual.messages().size()) return fail("Continue-on-error boundary changed");
        for (std::size_t i = 0; i < expected.messages().size(); ++i)
            if (expected.messages()[i].message != actual.messages()[i].message ||
                expected.messages()[i].context != actual.messages()[i].context)
                return fail("Continue-on-error diagnostic boundary changed");
        for (const auto& name : serial.graphOrder())
            if (serial.findGraph(name)->metadata("sequence") != parallel.findGraph(name)->metadata("sequence"))
                return fail("Failed graph did not run in a later stage");
    }
    {
        wolvrix::lib::core::Design owner;
        auto selected = owner.createUnpublishedGraph("unpublished");
        wolvrix::lib::ingest::node::establishInventory(*selected);
        PassManager manager;
        wolvrix::lib::ingest::node::configureRetention(manager.options());
        manager.addPass(std::make_unique<LocalSequence>("one"));
        PassDiagnostics diagnostics;
        if (!manager.runGraph(*selected, diagnostics).success ||
            !selected->metadata("firrtl.nodeRetention")) return fail("Unpublished graph missed retention");
        selected->createOperation(foreignKind);
        diagnostics.clear();
        if (manager.runGraph(*selected, diagnostics).success || diagnostics.messages().size() != 1 ||
            diagnostics.messages().front().message.find("Unsupported test operation") == std::string::npos)
            return fail("Unpublished graph missed input validation");
    }
    {
        wolvrix::lib::core::Design mixed;
        mixed.createGraph("ordinary");
        mixed.createGraph("foreign").createOperation(foreignKind);
        PassManager manager;
        manager.options().graphThreads = 4;
        manager.addPass(std::make_unique<LocalSequence>("one"));
        PassDiagnostics diagnostics;
        if (manager.runGraphPipeline(mixed, diagnostics).success || diagnostics.messages().size() != 1)
            return fail("Whole-design input rejection leaked graph kernel diagnostics");
        for (const auto& [name, graph] : mixed.graphs())
            if (graph->metadata("sequence")) return fail("Kernel ran before whole-design input validation");
    }

    // A graph may advance through its local chain before other graphs finish,
    // but published diagnostics retain the serial stage and graph order.
    for (const std::size_t threads : {1, 2, 4, 10}) {
        wolvrix::lib::core::Design serial;
        for (const auto name : {"z", "a", "middle"}) serial.createGraph(name);
        auto parallel = serial.clone();
        PassManager baseline, fused;
        fused.options().graphThreads = threads;
        for (const auto stage : {"one", "two", "three"}) {
            baseline.addPass(std::make_unique<LocalSequence>(stage));
            fused.addPass(std::make_unique<LocalSequence>(stage));
        }
        PassDiagnostics expected, actual;
        const auto old = baseline.run(serial, expected);
        const auto merged = fused.runGraphPipeline(parallel, actual, true);
        if (!old.success || !merged.success || !merged.changed || merged.stages.size() != 3 ||
            expected.messages().size() != actual.messages().size()) return fail("Local chain result mismatch");
        for (std::size_t i = 0; i < expected.messages().size(); ++i) {
            const auto& a = expected.messages()[i]; const auto& b = actual.messages()[i];
            if (a.kind != b.kind || a.message != b.message || a.context != b.context || a.passName != b.passName)
                return fail("Local chain changed diagnostic publication order");
        }
        for (const auto& name : serial.graphOrder())
            if (serial.findGraph(name)->metadata("sequence") != parallel.findGraph(name)->metadata("sequence"))
                return fail("Local chain did not preserve per-graph dependency order");
        PassManager failing;
        failing.options().graphThreads = threads;
        failing.addPass(std::make_unique<LocalSequence>("one", "a"));
        failing.addPass(std::make_unique<LocalSequence>("two"));
        PassDiagnostics failure;
        const auto failed = failing.runGraphPipeline(parallel, failure);
        if (failed.success || failed.stages.size() != 1) return fail("Local failure crossed the stage publication boundary");
        for (const auto& entry : failure.messages())
            if (entry.passName != "one") return fail("A later local stage published diagnostics after failure");
    }

    {
        wolvrix::lib::core::Design sources;
        for (const std::string file : {"first.sv", "second.fir"}) {
            auto& graph = sources.createGraph(file);
            const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign);
            graph.setOpSrcLoc(op, {.file = file, .line = 17, .column = 4});
        }
        PassManager manager;
        manager.addPass(std::make_unique<LocatedEmitter>());
        PassDiagnostics diagnostics;
        if (!manager.run(sources, diagnostics).success || diagnostics.messages().size() != 2)
            return fail("Expected multi-source located warnings");
        for (std::size_t i = 0; i < 2; ++i) {
            const auto& position = diagnostics.messages()[i].sourcePosition;
            if (!position || position->file != (i ? "second.fir" : "first.sv") || position->line != 17 || position->column != 4)
                return fail("Transform diagnostic lost owned source coordinates");
        }
    }

    // Case 1: pipeline order and aggregated changed flag
    {
        PassManager manager;
        manager.options().verbosity = PassVerbosity::Debug;
        PassDiagnostics diags;
        std::vector<std::string> order;

        PassRecord firstRecord;
        PassRecord secondRecord;

        auto firstPass = std::make_unique<RecordingPass>("first", firstRecord, order);
        firstPass->changedOnRun = true;
        manager.addPass(std::move(firstPass));

        auto secondPass = std::make_unique<RecordingPass>("second", secondRecord, order);
        manager.addPass(std::move(secondPass));

        PassManagerResult result = manager.run(design, diags);
        if (!result.success)
        {
            return fail("Expected transform pipeline to succeed");
        }
        if (!result.changed)
        {
            return fail("Expected pipeline to report aggregated changes");
        }
        if (order != std::vector<std::string>{"first", "second"})
        {
            return fail("Unexpected pass execution order");
        }
        if (!firstRecord.ran || !secondRecord.ran)
        {
            return fail("Expected both passes to run");
        }
        if (firstRecord.verbosity != PassVerbosity::Debug || secondRecord.verbosity != PassVerbosity::Debug)
        {
            return fail("Expected verbosity level to propagate through context");
        }
        if (!diags.empty())
        {
            return fail("Did not expect diagnostics for successful pipeline");
        }
    }

    // Case 2: failure short-circuits subsequent passes when stopOnError is true
    {
        PassManager manager;
        std::vector<std::string> order;
        PassRecord failingRecord;
        PassRecord tailRecord;

        auto failing = std::make_unique<RecordingPass>("fail", failingRecord, order);
        failing->failOnRun = true;
        manager.addPass(std::move(failing));

        auto tail = std::make_unique<RecordingPass>("tail", tailRecord, order);
        manager.addPass(std::move(tail));

        PassDiagnostics diags;
        PassManagerResult result = manager.run(design, diags);
        if (result.success)
        {
            return fail("Expected transform pipeline to fail when a pass reports failure");
        }
        if (order != std::vector<std::string>{"fail"})
        {
            return fail("stopOnError should prevent downstream passes after failure");
        }
        if (tailRecord.ran)
        {
            return fail("Trailing pass should not have executed after failure");
        }
    }

    // Case 3: diagnostics errors respect stopOnError option
    {
        PassManager manager;
        manager.options().stopOnError = false;
        std::vector<std::string> order;
        PassRecord diagRecord;
        PassRecord tailRecord;

        auto diagPass = std::make_unique<RecordingPass>("diag", diagRecord, order);
        diagPass->emitDiagError = true;
        manager.addPass(std::move(diagPass));

        auto tail = std::make_unique<RecordingPass>("tail", tailRecord, order);
        tail->changedOnRun = true;
        manager.addPass(std::move(tail));

        PassDiagnostics diags;
        PassManagerResult result = manager.run(design, diags);
        if (order != std::vector<std::string>{"diag", "tail"})
        {
            return fail("stopOnError disabled should allow pipeline to continue after diagnostics error");
        }
        if (!diags.hasError())
        {
            return fail("Diagnostics should record errors emitted by passes");
        }
        if (result.success)
        {
            return fail("Pipeline should report failure when diagnostics contain errors");
        }
        if (!result.changed)
        {
            return fail("Changes should still be aggregated even when diagnostics contain errors");
        }
    }

    // Case 4: session allows cross-pass data and resets per run
    {
        PassManager manager;
        bool sessionReused = false;

        manager.addPass(std::make_unique<SessionCheckEmpty>("check", sessionReused));
        manager.addPass(std::make_unique<SessionWriter>("write", 7));
        manager.addPass(std::make_unique<SessionReader>("read", 7));

        PassDiagnostics diags;
        PassManagerResult result = manager.run(design, diags);
        if (!result.success || diags.hasError())
        {
            return fail("Expected session pipeline to succeed on first run");
        }
        diags.clear();
        result = manager.run(design, diags);
        if (!result.success || diags.hasError())
        {
            return fail("Expected session pipeline to succeed on second run");
        }
        if (sessionReused)
        {
            return fail("Session values should be cleared between PassManager runs");
        }
    }

    // Case 5: verbosity filters diagnostics below threshold
    {
        PassManager manager;
        manager.options().verbosity = PassVerbosity::Warning;

        PassDiagnostics diags;
        manager.addPass(std::make_unique<VerbosityEmitter>());
        PassManagerResult result = manager.run(design, diags);
        if (!result.success)
        {
            return fail("Verbosity filtering should not fail the pipeline without errors");
        }
        std::size_t debugCount = 0;
        std::size_t infoCount = 0;
        std::size_t warnCount = 0;
        for (const auto &msg : diags.messages())
        {
            if (msg.kind == PassDiagnosticKind::Debug)
            {
                ++debugCount;
            }
            else if (msg.kind == PassDiagnosticKind::Info)
            {
                ++infoCount;
            }
            else if (msg.kind == PassDiagnosticKind::Warning)
            {
                ++warnCount;
            }
        }
        if (warnCount != 1)
        {
            return fail("Warning diagnostics should survive filtering");
        }
        if (infoCount != 0 || debugCount != 0)
        {
            return fail("Diagnostics below verbosity threshold should be filtered out");
        }
    }

    // Case 6: built-in stats pass reports counts
    {
        wolvrix::lib::core::Design designStats;
        wolvrix::lib::core::Graph &graph = designStats.createGraph("g");
        graph.createValue(graph.internSymbol("v0"), 1, false);
        graph.createValue(graph.internSymbol("v1"), 1, false);
        graph.createOperation(::wolvrix::lib::dialect::grh::op::assign, graph.internSymbol("op0"));

        PassManager manager;
        manager.options().verbosity = PassVerbosity::Info;
        manager.addPass(std::make_unique<StatsPass>());

        PassDiagnostics diags;
        PassManagerResult result = manager.run(designStats, diags);
        if (!result.success)
        {
            return fail("Expected stats pass to succeed");
        }
        if (diags.hasError())
        {
            return fail("Stats pass should not record errors");
        }
        if (diags.messages().empty())
        {
            return fail("Stats pass should emit a diagnostic with counts");
        }
        const auto &message = diags.messages().front();
        if (message.passName != "stats" || message.kind != PassDiagnosticKind::Info)
        {
            return fail("Stats pass should emit an info diagnostic");
        }
        if (message.message.find("\"graph_count\":1") == std::string::npos ||
            message.message.find("\"operation_count\":1") == std::string::npos ||
            message.message.find("\"value_count\":2") == std::string::npos ||
            message.message.find("\"value_bitwidth_total\":2") == std::string::npos ||
            message.message.find("\"value_widths\":") == std::string::npos ||
            message.message.find("\"1\":2") == std::string::npos ||
            message.message.find("\"operation_kinds\":") == std::string::npos ||
            message.message.find("\"grh.assign\":1") == std::string::npos ||
            message.message.find("\"register_widths\":") == std::string::npos ||
            message.message.find("\"latch_widths\":") == std::string::npos ||
            message.message.find("\"memory_widths\":") == std::string::npos ||
            message.message.find("\"memory_capacity_bits\":") == std::string::npos ||
            message.message.find("\"writeport_cone_depths\":") == std::string::npos ||
            message.message.find("\"writeport_cone_sizes\":") == std::string::npos ||
            message.message.find("\"writeport_cone_fanins\":") == std::string::npos ||
            message.message.find("\"comb_result_user_counts\":") == std::string::npos ||
            message.message.find("\"comb_op_fanout_sinks\":") == std::string::npos ||
            message.message.find("\"readport_fanout_sinks\":") == std::string::npos)
        {
            return fail("Stats pass diagnostic did not contain expected counts");
        }
    }

    // Case 7: stats pass reports direct user distribution for combinational results
    {
        wolvrix::lib::core::Design designStats;
        wolvrix::lib::core::Graph &graph = designStats.createGraph("g");

        const auto inA = graph.createValue(graph.internSymbol("a"), 1, false);
        const auto inB = graph.createValue(graph.internSymbol("b"), 1, false);
        graph.bindInputPort("a", inA);
        graph.bindInputPort("b", inB);

        const auto sum = graph.createValue(graph.internSymbol("sum"), 1, false);
        const auto add = graph.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                               graph.internSymbol("add0"));
        graph.addOperand(add, inA);
        graph.addOperand(add, inB);
        graph.addResult(add, sum);

        const auto neg = graph.createValue(graph.internSymbol("neg"), 1, false);
        const auto notOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                 graph.internSymbol("not0"));
        graph.addOperand(notOp, sum);
        graph.addResult(notOp, neg);
        graph.bindOutputPort("y", neg);

        const auto sysTask =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask,
                                  graph.internSymbol("display0"));
        graph.addOperand(sysTask, sum);
        graph.setAttr(sysTask, "name", std::string("$display"));

        PassManager manager;
        manager.options().verbosity = PassVerbosity::Info;
        manager.addPass(std::make_unique<StatsPass>());

        PassDiagnostics diags;
        PassManagerResult result = manager.run(designStats, diags);
        if (!result.success || diags.hasError())
        {
            return fail("Expected stats pass direct-user case to succeed");
        }
        if (diags.messages().empty())
        {
            return fail("Stats pass should emit a diagnostic for direct-user case");
        }

        const auto &message = diags.messages().front().message;
        if (message.find("\"comb_result_user_counts\":{\"0\":1,\"2\":1}") ==
                std::string::npos &&
            message.find("\"comb_result_user_counts\":{\"2\":1,\"0\":1}") ==
                std::string::npos)
        {
            return fail("Stats pass did not report expected combinational result user distribution");
        }
        if (message.find("\"comb_result_user_counts\":{\"max\":2,\"symbols\":[\"g::sum\"]}") ==
                std::string::npos &&
            message.find("\"comb_result_user_counts\":{\"max\":2,\"symbols\":[\"g::sum\",\"g::neg\"]}") ==
                std::string::npos)
        {
            return fail("Stats pass did not report expected max symbol for combinational result users");
        }
    }

    return 0;
}
