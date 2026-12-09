#include "transform/repcut_cost_model.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/repcut.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using namespace wolvrix::lib;
using namespace wolvrix::lib::transform;

namespace
{
    namespace grhOp = wolvrix::lib::dialect::grh::op;
    struct Fixture
    {
        core::Design design;
        core::Graph &graph = design.createGraph("cost_fixture");
        unsigned serial = 0;

        core::OperationId operation(core::OperationKind kind, std::vector<int32_t> operands,
                                   int32_t resultWidth)
        {
            const auto id = graph.createOperation(kind, graph.internSymbol("op" + std::to_string(serial++)));
            for (const auto width : operands)
            {
                const auto value = graph.createValue(graph.internSymbol("v" + std::to_string(serial++)), width, false);
                graph.addOperand(id, value);
            }
            if (kind == grhOp::registerWriteArrayPort || kind == grhOp::registerWriteArrayMaskPort)
            {
                graph.addOperand(id, graph.createValue(1, false));
                graph.setAttr(id, "eventEdge", std::vector<std::string>{"posedge"});
            }
            if (resultWidth > 0)
                graph.addResult(id, graph.createValue(graph.internSymbol("v" + std::to_string(serial++)), resultWidth, false));
            return id;
        }

        RepcutOperationCost cost(core::OperationKind kind, std::vector<int32_t> operands,
                                 int32_t resultWidth, RepcutCostModel model = RepcutCostModel::kVerilatorV1)
        {
            const auto id = operation(kind, operands, resultWidth);
            return estimateRepcutOperationCost(graph, graph.getOperation(id), model);
        }

        uint32_t memoryMaskCost(std::string literal,
                                RepcutCostModel model = RepcutCostModel::kVerilatorV1)
        {
            const auto id = operation(grhOp::registerWriteArrayMaskPort, {1, 8, 256, 256}, 0);
            const auto mask = graph.getOperation(id).operands()[3];
            const auto constant = graph.createOperation(grhOp::constant,
                                                        graph.internSymbol("mask" + std::to_string(serial++)));
            graph.setAttr(constant, "constValue", std::move(literal));
            graph.addResult(constant, mask);
            return estimateRepcutOperationCost(graph, graph.getOperation(id), model).weight;
        }
    };

    void check(bool condition, const char *message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

#if WOLVRIX_HAVE_MT_KAHYPAR
    void testInitialAssignmentReplay()
    {
        namespace grh = wolvrix::lib::dialect::grh;
        constexpr int32_t width = 8192;
        const auto populate = [&](core::Design &design) {
            auto &graph = design.createGraph("initial");
            design.markAsTop("initial");
            const auto a = graph.createValue(width, false);
            const auto b = graph.createValue(width, false);
            const auto enabled = graph.createValue(1, false);
            graph.bindInputPort("a", a);
            graph.bindInputPort("b", b);
            graph.bindInputPort("enabled", enabled);
            const auto mask = graph.createValue(width, false);
            const auto constant = graph.createTemporaryOperation(grhOp::constant);
            graph.setAttr(constant, "constValue", std::string("8192'h") + std::string(width / 4, 'f'));
            graph.addResult(constant, mask);
            const auto binary = [&](core::OperationKind kind, core::ValueId lhs, core::ValueId rhs) {
                const auto result = graph.createTemporaryValue(width, false);
                const auto operation = graph.createTemporaryOperation(kind);
                graph.addOperand(operation, lhs);
                graph.addOperand(operation, rhs);
                graph.addResult(operation, result);
                return result;
            };
            const auto shared = binary(grhOp::add, a, b);
            for (unsigned lane = 0; lane < 6; ++lane)
            {
                const auto name = "state_" + std::to_string(lane);
                const auto declaration = graph.createOperation(grhOp::latch, graph.internSymbol(name));
                grh::setStateLogicalType(graph, declaration, graph.valueLogicalType(a));
                const auto next = binary(lane % 2 == 0 ? grhOp::add : grhOp::sub, shared, lane % 2 == 0 ? a : b);
                const auto write = graph.createTemporaryOperation(grhOp::latchWritePort);
                graph.setAttr(write, "latchSymbol", name);
                graph.setAttr(write, "writerOrder", int64_t{0});
                for (const auto operand : {enabled, next, mask}) graph.addOperand(write, operand);
                const auto read = graph.createTemporaryOperation(grhOp::latchReadPort);
                graph.setAttr(read, "latchSymbol", name);
                const auto stored = graph.createTemporaryValue(width, false);
                graph.addResult(read, stored);
                const auto slice = graph.createTemporaryOperation(grhOp::sliceStatic);
                graph.addOperand(slice, stored);
                graph.setAttr(slice, "sliceStart", int64_t{0});
                graph.setAttr(slice, "sliceEnd", int64_t{7});
                const auto output = graph.createTemporaryValue(8, false);
                graph.addResult(slice, output);
                graph.bindOutputPort("out_" + std::to_string(lane), output);
            }
        };
        const auto run = [&](const RepcutOptions &options, core::SessionStore *session = nullptr) {
            core::Design design;
            populate(design);
            core::PassManager manager;
            manager.options().session = session;
            manager.options().verbosity = core::PassVerbosity::Info;
            manager.addPass(std::make_unique<RepcutPass>(options));
            core::PassDiagnostics diagnostics;
            const auto result = manager.run(design, diagnostics);
            if (!result.success)
            {
                for (const auto &diagnostic : diagnostics.messages()) std::cerr << diagnostic.message << '\n';
            }
            check(result.success && result.changed, "initial assignment fixture failed");
            for (const auto &diagnostic : diagnostics.messages())
            {
                if (diagnostic.message.starts_with("{\"pass\":\"repcut\""))
                    return diagnostic.message;
            }
            throw std::runtime_error("missing RepCut statistics");
        };
        RepcutOptions options{
            .path = "initial",
            .partitionCount = 2,
            .imbalanceFactor = 0.05,
            .workDir = (std::filesystem::path(WOLV_REPCUT_TEST_ARTIFACT_DIR) / "repcut_initial").string(),
            .mtKaHyParThreads = 1,
            .weightMode = RepcutWeightMode::kClosureAware,
            .costModel = RepcutCostModel::kGrhsimV1,
            .keepIntermediateFiles = true,
            .initialAssignment = "grhsim-terminal-v1",
        };
        const auto stats = run(options);
        check(stats.find("\"strategy\":\"grhsim-terminal-v1\",\"applied\":true") != std::string::npos &&
              stats.find("\"deferred_atoms\":6") != std::string::npos,
              "initial assignment did not place terminal output readers");
        std::ifstream labels(std::filesystem::path(options.workDir) / "initial_repcut_k2.hgr.closure-aware.part2");
        RepcutReplayAssignment assignment;
        uint32_t label;
        while (labels >> label) assignment.atomPartitions.push_back(label);
        check(labels.eof() && assignment.atomPartitions.size() == 12, "invalid effective assignment");
        core::SessionStore session;
        session.emplace("initial.repcut.replay_assignment",
            std::make_unique<core::SessionSlotValue<RepcutReplayAssignment>>(std::move(assignment)));
        options.initialAssignment = "solver";
        options.partitioner = "assignment-replay";
        options.workDir += "_replay";
        const auto replay = run(options, &session);
        const auto number = [](std::string_view text, std::string_view key) {
            const auto pos = text.find(key);
            check(pos != std::string_view::npos, "missing exact closure metric");
            return std::stoull(std::string(text.substr(pos + key.size())));
        };
        for (const auto key : {"\"exact_partition_load_sum\":", "\"exact_partition_load_max\":",
                               "\"referenced_unique_weight\":"})
        {
            check(number(stats, key) == number(replay, key), "initial result disagrees with independent exact replay");
        }
    }
#endif
}

int main()
{
    try
    {
        Fixture f;
        check(RepcutOptions{}.costModel == RepcutCostModel::kLegacy, "default must stay legacy");
        check(repcutCostModelName(RepcutCostModel::kVerilatorV1) == "verilator-v1", "versioned name");
        check(repcutCostModelName(RepcutCostModel::kVerilatorLoweredV1) == "verilator-lowered-v1",
              "lowered versioned name");
        check(repcutCostModelName(RepcutCostModel::kGrhsimV1) == "grhsim-v1", "GrhSIM versioned name");
        for (const auto width : {32, 64, 65, 128, 256, 1024})
        {
            const auto words = width <= 64 ? 1u : (width + 31u) / 32u;
            const auto add = f.cost(grhOp::add, {width, width}, width);
            const auto reduction = f.cost(grhOp::reduceOr, {width}, 1);
            const auto slice = f.cost(grhOp::sliceStatic, {width}, 8);
            const auto dynamic = f.cost(grhOp::sliceDynamic, {width, 32}, 8);
            check(add.weight == 2 * words && !add.usedLegacyFallback, "add word scaling");
            check(reduction.weight == words, "reduction must use input width");
            check(slice.weight == 1 && dynamic.weight == 4, "narrow slices do not scan all source words");
            check(f.cost(grhOp::logicNot, {width}, 1).weight == words, "wide boolean conversion");
            check(f.cost(grhOp::eq, {width, width}, 1).weight == 2 * words, "comparison input width");
            check(f.cost(grhOp::shl, {width, 16}, width).weight == 2 * words, "wide shift output width");
            check(f.cost(grhOp::add, {width, width}, width, RepcutCostModel::kLegacy).weight == 2,
                  "legacy add golden weight");
            check(f.cost(grhOp::reduceOr, {width}, 1, RepcutCostModel::kLegacy).weight == 1,
                  "legacy reduction golden weight");
            std::cout << "width=" << width << " add=" << add.weight << " reduce_or=" << reduction.weight
                      << " slice8=" << slice.weight << " dynamic_slice8=" << dynamic.weight << '\n';
        }
        check(f.cost(grhOp::registerWriteArrayMaskPort, {1, 8, 256, 256}, 0).weight == 513,
              "dynamic memory mask per-bit rule/data operand 2");
        check(f.memoryMaskCost("256'hffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
                              RepcutCostModel::kVerilatorLoweredV1) == 9,
              "contiguous lowered memory write uses one part-select");
        check(f.cost(grhOp::registerWriteArrayMaskPort, {1, 64, 256, 256}, 0).weight == 513,
              "address width must not replace data width");
        const auto registerWrite = f.cost(grhOp::registerWriteMaskPort, {1, 256, 256, 1}, 0);
        check(registerWrite.weight == 5 && registerWrite.usedLegacyFallback,
              "uncalibrated partial register writes fall back using data operand 1");
        check(f.memoryMaskCost("256'h0") == 1, "zero memory mask");
        check(f.memoryMaskCost("'0") == 1, "unbased zero memory mask");
        check(f.memoryMaskCost("'1") == 513, "unbased one retains conservative mask rule");
        check(f.memoryMaskCost("256'hx") == 513, "unknown mask stays conservative");
        check(f.memoryMaskCost("256'hffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff") == 9,
              "whole-row memory write");
        check(f.memoryMaskCost("256'h5") == 3, "partial memory mask counts enabled bits");
        check(f.memoryMaskCost("256'hff", RepcutCostModel::kVerilatorLoweredV1) == 9,
              "lowered partial contiguous memory mask uses one run");
        for (const auto kind : {grhOp::mul, grhOp::div, grhOp::mod, grhOp::dpicCall, grhOp::registerReadArrayPort})
        {
            const auto id = f.operation(kind, {256, 256}, 256);
            const auto op = f.graph.getOperation(id);
            const auto candidate = estimateRepcutOperationCost(f.graph, op, RepcutCostModel::kVerilatorV1);
            check(candidate.usedLegacyFallback && candidate.weight ==
                  estimateRepcutOperationCost(f.graph, op, RepcutCostModel::kLegacy).weight, "explicit fallback");
        }
        check(f.cost(grhOp::registerWriteArrayMaskPort, {1, 8, std::numeric_limits<int32_t>::max(), 1}, 0).weight ==
              std::numeric_limits<uint32_t>::max() - 1u, "saturation must not alias cache sentinel");
        const auto grhsim = RepcutCostModel::kGrhsimV1;
        for (const auto width : {1, 32, 64, 65, 128, 256, 1024})
        {
            const auto words = (width + 63u) / 64u;
            check(f.cost(grhOp::bitAnd, {width, width}, width, grhsim).weight == words,
                  "GrhSIM uses 64-bit words");
            check(f.cost(grhOp::reduceOr, {width}, 1, grhsim).weight == words,
                  "GrhSIM reduction uses input width");
            check(f.cost(grhOp::add, {width, width}, width, grhsim).weight == (words == 1 ? 1 : 3 * words),
                  "GrhSIM scalar add and wide carry chain");
            check(f.cost(grhOp::sliceDynamic, {65536, 32}, width, grhsim).weight == 2 + 2 * words,
                  "GrhSIM narrow slice must not scan wide source");
            check(f.cost(grhOp::registerWriteArrayMaskPort, {1, 8, width, width}, 0, grhsim).weight == 2 + 5 * words,
                  "GrhSIM dynamic write stages and merges words, not individual bits");
            check(f.cost(grhOp::registerWriteMaskPort, {1, width, width, 1}, 0, grhsim).weight == 2 + 5 * words,
                  "GrhSIM register write uses data operand 1");
        }
        check(f.cost(grhOp::logicAnd, {1, 1}, 1, grhsim).weight == 1, "GrhSIM bool inputs need no truth conversion");
        check(f.cost(grhOp::logicAnd, {128, 1}, 1, grhsim).weight == 3, "GrhSIM wide truth conversion");
        check(f.memoryMaskCost("256'h0", grhsim) == 1, "GrhSIM zero mask");
        check(f.memoryMaskCost("256'hffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff", grhsim) == 14,
              "GrhSIM full mask has no merge pass");
        check(f.memoryMaskCost("256'h5", grhsim) == 22 && f.memoryMaskCost("256'hx", grhsim) == 22,
              "GrhSIM partial and unknown masks remain word-wise");
        const auto shaped = f.graph.createOperation(grhOp::registerDecl, f.graph.internSymbol("shaped"));
        dialect::grh::setStateLogicalType(f.graph, shaped,
            {core::ValueType::Logic, 438, false, core::LogicDomain::TwoState, {2, 3}});
        const auto prefixWrite = f.operation(grhOp::registerWriteArrayMaskPort, {1, 64, 219, 219}, 0);
        f.graph.setAttr(prefixWrite, "regSymbol", std::string("shaped"));
        check(estimateRepcutOperationCost(f.graph, prefixWrite, grhsim).weight == 32,
              "GrhSIM counts two words per 73-bit row across a three-row masked prefix");
        const auto wholeWrite = f.operation(grhOp::registerWritePort, {1, 438, 1}, 0);
        f.graph.setAttr(wholeWrite, "regSymbol", std::string("shaped"));
        const auto fill = f.operation(grhOp::registerFillPort, {1, 73, 1}, 0);
        f.graph.setAttr(fill, "regSymbol", std::string("shaped"));
        check(estimateRepcutOperationCost(f.graph, wholeWrite, grhsim).weight == 38 &&
              estimateRepcutOperationCost(f.graph, fill, grhsim).weight == 38,
              "GrhSIM whole and broadcast writes charge each unmasked stored row");
        check(f.cost(grhOp::dpicCall, {64}, 0, grhsim).usedLegacyFallback,
              "external effect work must remain an explicit fallback");
        check(f.cost(grhOp::mul, {std::numeric_limits<int32_t>::max()},
                     std::numeric_limits<int32_t>::max(), grhsim).weight ==
              std::numeric_limits<uint32_t>::max() - 1u, "GrhSIM saturation excludes cache sentinel");
        for (const auto width : {1, 128})
        {
            const auto producer = f.operation(grhOp::bitXor, {width, width}, width);
            const auto value = f.graph.getOperation(producer).results()[0];
            const auto consumer = f.operation(grhOp::bitAnd, {}, width);
            f.graph.addOperand(consumer, value);
            f.graph.addOperand(consumer, value);
            const auto words = (width + 63u) / 64u;
            check(estimateRepcutOperationCost(f.graph, f.graph.getOperation(producer), grhsim).weight == words,
                  "two operand uses in one consumer do not imply boundary storage");
            const auto secondConsumer = f.operation(grhOp::bitNot, {}, width);
            f.graph.addOperand(secondConsumer, value);
            check(estimateRepcutOperationCost(f.graph, f.graph.getOperation(producer), grhsim).weight == 3 * words + 1,
                  "distinct consumers add word-scaled comparison, store and dirty work");
            check(estimateRepcutOperationCost(f.graph, f.graph.getOperation(producer), RepcutCostModel::kVerilatorV1).weight ==
                  (width <= 64 ? 1u : (width + 31u) / 32u), "boundary proxy must not affect Verilator");
            for (unsigned index = 0; index < 12; ++index)
                f.graph.addOperand(f.operation(grhOp::bitNot, {}, width), value);
            check(estimateRepcutOperationCost(f.graph, f.graph.getOperation(producer), grhsim).weight == 3 * words + 1,
                  "heap-backed user lists retain their owner during cost estimation");
        }
        const auto stagedProducer = f.operation(grhOp::bitXor, {128, 128}, 128);
        const auto stagedValue = f.graph.getOperation(stagedProducer).results()[0];
        const auto write = f.operation(grhOp::latchWritePort, {1}, 0);
        f.graph.addOperand(write, stagedValue);
        const auto mask = f.operation(grhOp::constant, {}, 128);
        f.graph.setAttr(mask, "constValue", std::string("128'hffffffffffffffffffffffffffffffff"));
        f.graph.addOperand(write, f.graph.getOperation(mask).results()[0]);
        check(estimateRepcutOperationCost(f.graph, f.graph.getOperation(stagedProducer), grhsim).weight == 4,
              "compute-to-commit result includes a persistent word store");
        const auto invalid = static_cast<RepcutCostModel>(999);
        check(repcutCostModelName(invalid) == "unknown", "unknown model name");
        bool rejected = false;
        try { (void)f.cost(grhOp::add, {8, 8}, 8, invalid); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "unknown model must not silently fall back");
        for (const auto token : {"legacy", "verilator-v1", "verilator-lowered-v1", "grhsim-v1"})
        {
            std::string error;
            const std::string option = std::string("-cost-model=") + token;
            check(makePass("repcut", std::vector<std::string_view>{option}, error) != nullptr, "equals cost-model option");
            check(makePass("repcut", std::vector<std::string_view>{"-cost-model", token, "-weight-mode", "closure-aware"}, error) != nullptr,
                  "orthogonal separated option");
        }
        for (const auto token : {"", "gsim", "grhsim", "VERILATOR-V1", "verilator"})
        {
            std::string error;
            check(makePass("repcut", std::vector<std::string_view>{"-cost-model", token}, error) == nullptr, "strict model validation");
        }
        std::string error;
        check(makePass("repcut", std::vector<std::string_view>{"-cost-model"}, error) == nullptr, "missing model value");
        check(makePass("repcut", std::vector<std::string_view>{
                   "-cost-model=grhsim-v1", "-weight-mode=closure-aware",
                   "-initial-assignment", "grhsim-terminal-state-v1", "-initial-core-imbalance-factor=0.12",
                   "-communication-weight-scale", "2", "-communication-receiver-weight-scale=3",
                   "-communication-value-edge-weight-scale=4"}, error) != nullptr,
              "initial and communication option parsing");
        for (const std::string_view option : {"-initial-assignment=unknown", "-initial-core-imbalance-factor=inf",
                                             "-communication-weight-scale=0",
                                             "-communication-receiver-weight-scale=-1",
                                             "-communication-value-edge-weight-scale=4294967296"})
        {
            check(makePass("repcut", std::vector{option}, error) == nullptr, "invalid model option accepted");
        }
#if WOLVRIX_HAVE_MT_KAHYPAR
        testInitialAssignmentReplay();
#endif
    }
    catch (const std::exception &error)
    {
        std::cerr << "[repcut-cost-model] " << error.what() << '\n';
        return 1;
    }
    return 0;
}
