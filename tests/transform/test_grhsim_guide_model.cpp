#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "grhsim_guide_fixture.hpp"
#include "transform/grhsim-guide/hot-classification.hpp"
#include "transform/grhsim-guide/model.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-partition/events.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace core = wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace transform = wolvrix::lib::transform;
namespace cost = transform::cost;
namespace guide = transform::guide;
namespace partition = transform::partition;

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

void testEmptyModel()
{
    const guide::Model model;
    constexpr core::GraphId graph{1, 1};
    constexpr core::ValueId value{1, 1, graph};
    constexpr core::OperationId operation{1, 1, graph};
    constexpr core::ValueId condition{2, 1, graph};
    require(model.sampleCount() == 0, "Expected an empty sample");

    const auto changed = model.chg(value);
    const auto needed = model.need(operation);
    const auto trueWhen = model.tru(condition);
    const guide::BitView records[]{changed, needed, trueWhen};
    for (const auto record : records) {
        require(record.samples == 0 && record.words.empty(), "Expected an empty record");
        require(guide::count(record) == 1 && guide::frequency(1, record.samples) == 1.0,
                "Unknown activity must be treated as always active");
    }
    require(guide::countOr(changed, needed) == 1, "Expected always-active union");
    require(guide::countAnd(needed, trueWhen) == 1, "Expected always-active intersection");
    require(guide::countAndNot(changed, needed) == 0 && guide::frequency(0, model.sampleCount()) == 0.0,
            "Always-active records have no exclusive cycles");
    require(model.size(operation) == 1 && model.size(grh::op::add, 8) == 1, "Expected the default size");
}

void testSampleQueries()
{
    // Only the low eight bits are sampled cycles.
    const std::uint64_t aWords[]{0b011'01100100};
    const std::uint64_t bWords[]{0b110'00100101};
    const guide::BitView a{aWords, 8};
    const guide::BitView b{bWords, 8};
    require(guide::count(a) == 3 && guide::count(b) == 3, "Expected three active cycles in each record");
    require(guide::countAnd(a, b) == 2, "Expected two shared cycles");
    require(guide::countAndNot(a, b) == 1, "Expected one cycle exclusive to A");
    require(guide::countAndNot(b, a) == 1, "Expected one cycle exclusive to B");
    require(guide::countOr(a, b) == 4, "Expected four active cycles in the union");
    require(guide::frequency(guide::countOr(a, b), a.samples) == 0.5, "Expected activity in half the sample");
}

void testStaticSizes()
{
    require(guide::estimateEmissionSize(grh::op::constant, 64) == 1, "Scalar literal is one result store");
    require(guide::estimateEmissionSize(grh::op::constant, 65) == 4, "Wide literal needs two shifted limbs");
    require(guide::estimateEmissionSize(grh::op::div, 8) == 4, "Division includes a zero guard");
    require(!guide::estimateEmissionSize(grh::op::registerDecl, 8), "State declarations have no estimate");
}

void runGuidePass(core::Design& design, core::SessionStore& session, std::span<const std::string_view> arguments)
{
    const auto revision = design.revision();
    core::PassManagerOptions options;
    options.session = &session;
    core::PassManager manager(options);
    std::string error;
    auto pass = transform::makePass("grhsim-guide", arguments, error);
    require(pass != nullptr, error);
    manager.addPass(std::move(pass));
    core::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    require(result.success, diagnostics.messages().empty() ? "Guide model pass failed"
                                                           : diagnostics.messages().front().message);
    require(design.revision() == revision, "Guide model pass changed the graph");
}

void testGuidePass()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    core::SessionStore session;
    runGuidePass(design, session, {});
    const auto& model = core::requireSessionValue<guide::Model>(&session, guide::modelSessionKey(graph));
    require(model.sampleCount() == 0, "Guide model pass did not publish an empty model");
    require(guide::TargetTopology::forThreads(16).isSingleCcd(), "Guide guessed two groups for 16 threads");
    const std::string_view invalidLayout[]{"-target-threads=12", "-ccd-count=5"};
    std::string layoutError;
    require(!transform::makePass("grhsim-guide", invalidLayout, layoutError) && !layoutError.empty(),
            "Guide accepted a fractional group width");
    for (std::string_view option : {"-source=profile", "-source=bool-diff", "-sample-signatures=x",
                                    "-rdtsc-weights=x", "-scenario-weights=x",
                                    "-silicon-cal=x", "-allow-cross-topology-tsv"}) {
        std::string error;
        const std::string_view args[]{option};
        require(!transform::makePass("grhsim-guide", args, error) && !error.empty(),
                "External profile options must not be accepted");
    }
    std::string error;
    const std::string_view args[]{"-in-memory", "-partition-mode=graph", "-partition-profile=x"};
    require(!transform::makePass("grhsim-partition-merge", args, error) && !error.empty(),
            "External partition frequencies must not be accepted");
}

void testPredefinedGuidePass()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};
    const auto input = [&](std::string_view name, const core::LogicalType& type) {
        const auto value = graph.createTemporaryValue(type);
        graph.bindInputPort(name, value);
        return value;
    };
    const auto op = [&](core::OperationKind kind, std::initializer_list<core::ValueId> operands,
                        const core::LogicalType& type) {
        const auto operation = graph.createTemporaryOperation(kind);
        for (const auto operand : operands)
            graph.addOperand(operation, operand);
        graph.addResult(operation, graph.createTemporaryValue(type));
        return operation;
    };
    const auto result = [&](core::OperationId operation) { return graph.opResults(operation).front(); };
    const auto reset = input("reset", bit);
    const auto clock = input("clock", bit);
    const auto data = input("data", byte);
    const auto control = input("enable", bit);
    const auto oneOp = op(grh::op::constant, {}, bit);
    graph.setAttr(oneOp, "constValue", std::string("'1"));
    const auto zeroOp = op(grh::op::constant, {}, bit);
    graph.setAttr(zeroOp, "constValue", std::string("'0"));
    const auto edge = op(sim::op::edgeDetect, {clock}, bit);
    graph.setAttr(edge, "edge", std::string("posedge"));
    const auto decl = graph.createOperation(grh::op::registerDecl, graph.internSymbol("state"));
    grh::setStateLogicalType(graph, decl, byte);
    const auto read = op(grh::op::registerReadPort, {}, byte);
    graph.setAttr(read, "regSymbol", std::string("state"));
    const auto writer = [&](core::ValueId fire, core::ValueId enable) {
        const auto operation = graph.createTemporaryOperation(sim::op::registerWritePort);
        for (const auto operand : {fire, enable, data})
            graph.addOperand(operation, operand);
        graph.setAttr(operation, "regSymbol", std::string("state"));
    };
    writer(result(edge), reset);
    writer(result(oneOp), control);
    const auto controlAlias = op(grh::op::assign, {control}, bit);
    const auto mux = op(grh::op::mux, {result(controlAlias), result(read), data}, byte);
    const auto add = op(grh::op::add, {result(read), data}, byte);
    const auto differentOrder = op(grh::op::bitXor, {data, result(read)}, byte);
    const auto never = op(grh::op::mux, {result(zeroOp), result(mux), result(add)}, byte);

    core::SessionStore session;
    const std::string_view options[]{"-source=predefined", "-ccd-count=2", "-target-threads=12"};
    setenv("GRHSIM_REPCUT_SILICON_CAL", "missing-calibration", 1);
    runGuidePass(design, session, options);
    unsetenv("GRHSIM_REPCUT_SILICON_CAL");
    const auto& model = core::requireSessionValue<guide::Model>(&session, guide::modelSessionKey(graph));
    require(!model.hasSiliconCalibration(), "Static guide must not use external calibration");
    require(model.targetTopology().ccdCount == 2 && model.targetTopology().coresPerCcd == 6,
            "Guide lost the requested 2x6 layout");
    const auto word = [](guide::BitView record) {
        require(record.samples == 64 && record.words.size() == 1, "Expected a one-word synthetic record");
        return record.words.front();
    };
    require(word(model.tru(reset)) == 0xf && guide::count(model.tru(result(edge))) == 32,
            "Expected reset and clock edge records");
    require(word(model.tru(result(oneOp))) == std::numeric_limits<std::uint64_t>::max() &&
                word(model.tru(graph.opOperands(never).front())) == 0,
            "Expected constant true and false conditions");
    require(word(model.tru(control)) == word(model.tru(result(controlAlias))),
            "A condition and its assignment alias must share a record");
    const auto stateChange = (word(model.tru(reset)) & word(model.tru(result(edge)))) |
                             word(model.tru(control));
    require(word(model.chg(result(read))) == stateChange && word(model.need(read)) == 0,
            "State changes use the union of write conditions and a scalar read has no operands");
    require(guide::count(model.chg(reset)) == 2 && guide::count(model.chg(clock)) == 64 &&
                guide::count(model.chg(control)) == 8 && guide::count(model.chg(data)) == 16 &&
                word(model.chg(result(oneOp))) == 0,
            "Expected the port change classes and a never-changing constant");
    const auto need = stateChange | word(model.chg(data));
    require(word(model.need(add)) == need && word(model.need(differentOrder)) == need &&
                word(model.chg(result(add))) == need,
            "The union of the same state and input must give the same need and result changes");

    auto extended = model;
    const auto saved = extended.chg(result(controlAlias));
    const auto clone = op(grh::op::assign, {control}, bit);
    guide::inheritClonedRecords(extended, controlAlias, clone, result(controlAlias), result(clone));
    require(word(extended.need(clone)) == word(model.need(controlAlias)) &&
                word(extended.chg(result(clone))) == word(saved) &&
                word(extended.tru(result(clone))) == word(model.tru(result(controlAlias))) &&
                extended.size(clone) == model.size(controlAlias),
            "Cloning must preserve the original need, change, truth, and size");
    require(guide::count(model.need(clone)) == 64, "Updating one model copy must preserve the other copy");
}

class SampleFixture {
public:
    SampleFixture()
    {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        directory_ = std::filesystem::temp_directory_path() / ("grhsim-guide-test-" + std::to_string(nonce));
        require(std::filesystem::create_directory(directory_), "Cannot create test directory");
    }

    ~SampleFixture()
    {
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }

    SampleFixture(const SampleFixture&) = delete;
    SampleFixture& operator=(const SampleFixture&) = delete;

    std::filesystem::path prefix() const { return directory_ / "sample"; }

    // Test rows each have eight phases. Negative means absent, zero means measured low.
    void writeRows(std::string_view suffix, std::initializer_list<int> rows) const
    {
        auto path = prefix();
        path += suffix;
        std::ofstream output(path, std::ios::binary);
        const auto writeLittle = [&](std::uint64_t value) {
            for (int byte = 0; byte < 8; ++byte)
                output.put(static_cast<char>((value >> (8 * byte)) & 0xff));
        };
        output << "GrhSig01";
        writeLittle(rows.size());
        writeLittle(8);
        writeLittle(std::ranges::count_if(rows, [](int row) { return row > 0; }));
        constexpr auto zeroRow = std::numeric_limits<std::uint64_t>::max();
        auto rowOffset = 32 + rows.size() * 8;
        for (const auto row : rows)
            writeLittle(row < 0 ? zeroRow - 1 : row == 0 ? zeroRow : rowOffset++);
        for (const auto row : rows) {
            if (row > 0)
                output.put(static_cast<char>(row));
        }
        output.close();
        require(output.good(), "Cannot write test signatures");
    }

    void writeSizes() const
    {
        std::ofstream output(prefix().string() + ".size.tsv");
        output << "kind\twidth\tsize\ngrh.bitNot\t1\t2\ngrh.bitXor\t1\t2\ngrh.mux\t1\t3\n";
        output.close();
        require(output.good(), "Cannot write test sizes");
    }

private:
    std::filesystem::path directory_;
};

void testSampledGuidePass()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const auto erasedValue = graph.createTemporaryValue(bit);
    const auto erasedOp = graph.createTemporaryOperation(grh::op::bitNot);
    require(graph.eraseValue(erasedValue) && graph.eraseOp(erasedOp), "Cannot create ID gaps for the test");
    const auto guard = graph.createTemporaryValue(bit);
    const auto clearGuard = graph.createTemporaryValue(bit);
    const auto addNot = [&] {
        const auto operation = graph.createTemporaryOperation(grh::op::bitNot);
        graph.addOperand(operation, guard);
        graph.addResult(operation, graph.createTemporaryValue(bit));
        return operation;
    };
    const auto a = addNot();
    const auto b = addNot();
    const auto absentGuard = graph.opResults(a).front();
    require(a.index != 1 && guard.index != 1, "Expected physical IDs to differ from serial IDs");

    const SampleFixture input;
    input.writeRows(".signatures.bin", {0b01100100, 0, 0, 0});
    input.writeRows(".need.signatures.bin", {0b01100100, 0b00100101});
    input.writeRows(".tru.signatures.bin", {0b00100101, 0, -1, -1});
    input.writeSizes();
    const auto model = guide::GuideModelFixture::load(graph, input.prefix());
    require(model.sampleCount() == 8, "Expected eight sampled phases");
    require(guide::count(model.chg(guard)) == 3 && guide::count(model.chg(clearGuard)) == 0,
            "Expected measured changes keyed by live graph IDs");
    require(guide::count(model.tru(clearGuard)) == 0 && guide::count(model.tru(absentGuard)) == 8,
            "Expected measured false to differ from absent");
    require(model.size(a) == 2 && model.size(grh::op::bitNot, 1) == 2, "Expected the loaded static size");

    require(model.executionFrequency(a) == 3.0 / 8 && model.executionFrequency(b) == 3.0 / 8,
            "Execution frequency must count need bits");
    require(model.mergedWakeFrequency(a, b) == 4.0 / 8,
            "Merged wake frequency must count four phases");
    require(model.companionCycles(a, b) == 1 && model.companionCycles(b, a) == 1,
            "Expected one companion phase in each direction");
    require(model.guardedExecutionFrequency(a, guard) == 2.0 / 8 &&
                model.guardedExecutionFrequency(a, clearGuard) == 0 &&
                model.guardedExecutionFrequency(a, absentGuard) == 3.0 / 8,
            "Guarded frequency must count the measured intersection");
    auto staleOp = a;
    ++staleOp.generation;
    const auto& other = design.createGraph("other");
    auto foreignValue = guard;
    foreignValue.graph = other.id();
    require(model.executionFrequency(staleOp) == 1 && model.size(staleOp) == 1,
            "A stale operation ID must use the unknown fallback");
    require(guide::count(model.chg(foreignValue)) == 8, "Other graphs' IDs must not resolve here");

    input.writeRows(".need.signatures.bin", {0b01100100});
    bool rejected = false;
    try {
        guide::GuideModelFixture::load(graph, input.prefix());
    } catch (const std::runtime_error& error) {
        rejected = std::string_view(error.what()).find("key count") != std::string_view::npos;
    }
    require(rejected, "Expected a key-count mismatch to reject the model");
}

void testSameActivityPartition()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const auto input = [&](std::string_view name) {
        const auto value = graph.createValue(graph.internSymbol(name), bit);
        graph.bindInputPort(name, value);
        return value;
    };
    const auto x = input("x");
    const auto y = input("y");
    const auto z = input("z");
    const auto r = input("r");
    const auto s = input("s");
    const auto t = input("t");
    const auto output = [&](core::OperationKind kind, std::string_view name,
                            std::initializer_list<core::ValueId> operands) {
        const auto operation = graph.createTemporaryOperation(kind);
        for (const auto operand : operands)
            graph.addOperand(operation, operand);
        const auto value = graph.createTemporaryValue(bit);
        graph.addResult(operation, value);
        graph.bindOutputPort(name, value);
        return value;
    };
    const auto a = output(grh::op::bitNot, "a", {x});
    const auto b = output(grh::op::bitXor, "b", {a, y});
    const auto c = output(grh::op::mux, "c", {z, a, b});
    const auto d = output(grh::op::bitXor, "d", {a, r});
    const auto e = output(grh::op::bitXor, "e", {d, s});
    const auto f = output(grh::op::bitNot, "f", {t});

    const SampleFixture fixture;
    fixture.writeRows(".signatures.bin", {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    fixture.writeRows(".need.signatures.bin", {0b0011, 0b0101, 0b0011, 0b0011, 0b0011, 0b0011});
    fixture.writeRows(".tru.signatures.bin", {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1});
    fixture.writeSizes();
    const auto model = guide::GuideModelFixture::load(graph, fixture.prefix());

    const auto run = [&](bool enabled, const guide::Model& guideModel) {
        partition::Schedule schedule;
        schedule.sameActivity = enabled;
        schedule.partitionMode = partition::PartitionMode::Equal;
        schedule.cones = partition::classifyCones(graph, 1, true);
        partition::coarsenGraph(graph, schedule, 1);
        partition::partitionGraph(graph, schedule, 1, guideModel);
        partition::orderGraph(graph, schedule, 1);
        const auto errors = partition::verifySchedule(graph, schedule, 1);
        require(errors.empty(), errors.empty() ? "" : errors.front());
        return schedule;
    };
    const auto inactive = run(false, model);
    const auto unsampled = run(true, guide::Model{});
    require(inactive.nodes.size() == 6 && unsampled.nodes.size() == 6 &&
                !inactive.partitionMetrics.sameActivity && !unsampled.partitionMetrics.sameActivity,
            "Same-activity merging must be disabled without both the option and samples");

    const auto active = run(true, model);
    const auto& metrics = active.partitionMetrics.sameActivity.value();
    require(metrics.before == 6 && metrics.after == 4 && metrics.adjacentPairs == 3 &&
                metrics.alreadyTogether == 0 && metrics.broughtTogether == 2 && metrics.alternatePath == 1,
            "Expected two same-activity contractions and one alternate-path refusal");
    const auto hasNode = [&](std::initializer_list<core::ValueId> results) {
        return std::ranges::any_of(active.nodes, [&](const partition::Node& node) {
            return std::ranges::equal(node.members, results, {}, std::identity{},
                                      [&](core::ValueId value) { return graph.valueDef(value); });
        });
    };
    require(hasNode({a, d, e}) && hasNode({b}) && hasNode({c}) && hasNode({f}),
            "Same-activity merging must respect exact signatures, direct edges and alternate paths");
}

void testSameActivityPrivateReservation()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const auto input = [&](std::string_view name) {
        const auto value = graph.createValue(graph.internSymbol(name), bit);
        graph.bindInputPort(name, value);
        return value;
    };
    const auto x = input("x");
    const auto y = input("y");
    const auto z = input("z");
    const auto result = [&](core::OperationKind kind, std::initializer_list<core::ValueId> operands) {
        const auto operation = graph.createTemporaryOperation(kind);
        for (const auto operand : operands)
            graph.addOperand(operation, operand);
        const auto value = graph.createTemporaryValue(bit);
        graph.addResult(operation, value);
        return value;
    };
    const auto producer = result(grh::op::bitNot, {x});
    const auto reader = result(grh::op::bitXor, {producer, y});
    const auto peer = result(grh::op::bitXor, {reader, z});
    graph.bindOutputPort("reader", reader);
    graph.bindOutputPort("peer", peer);

    const SampleFixture fixture;
    fixture.writeRows(".signatures.bin", {1, 2, 2, 1, 3, 3});
    fixture.writeRows(".need.signatures.bin", {1, 3, 3});
    fixture.writeRows(".tru.signatures.bin", {-1, -1, -1, -1, -1, -1});
    fixture.writeSizes();
    const auto model = guide::GuideModelFixture::load(graph, fixture.prefix());
    const auto run = [&](bool reserve) {
        partition::Schedule schedule;
        schedule.capacity = 2;
        schedule.partitionMode = partition::PartitionMode::Equal;
        schedule.sameActivity = true;
        schedule.activityReservePrivate = reserve;
        schedule.cones = partition::classifyCones(graph, 1, true);
        partition::coarsenGraph(graph, schedule, 1);
        partition::partitionGraph(graph, schedule, 1, model);
        return schedule.partitionMetrics;
    };
    const auto unreserved = run(false);
    require(unreserved.sameActivity->broughtTogether == 1 && unreserved.privateMerges == 0,
            "An unreserved same-activity merge must fill the reader node");
    const auto reserved = run(true);
    require(reserved.sameActivity->capacity == 0 && reserved.sameActivity->reservedCapacity == 1 &&
                reserved.privateMerges == 1,
            "Reservation must leave capacity for the private producer");
}

void testSplitActivityPartition(bool cyclicGroups)
{
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const auto input = graph.createValue(graph.internSymbol("in"), bit);
    graph.bindInputPort("in", input);
    auto previous = input;
    for (int i = 0; i < 8; ++i) {
        const auto operation = graph.createTemporaryOperation(grh::op::bitNot);
        graph.addOperand(operation, cyclicGroups ? previous : input);
        previous = graph.createTemporaryValue(bit);
        graph.addResult(operation, previous);
        graph.bindOutputPort("out" + std::to_string(i), previous);
    }

    const SampleFixture fixture;
    fixture.writeRows(".signatures.bin", {255, 0, 0, 0, 0, 0, 0, 0, 0});
    fixture.writeRows(".need.signatures.bin", {0, 255, 0, 255, 0, 255, 0, 255});
    fixture.writeRows(".tru.signatures.bin", {-1, -1, -1, -1, -1, -1, -1, -1, -1});
    fixture.writeSizes();
    const auto model = guide::GuideModelFixture::load(graph, fixture.prefix());

    const auto run = [&](bool enabled, const guide::Model& guideModel,
                         std::size_t minimum = partition::defaultSplitActivityMinMembers) {
        partition::Schedule schedule;
        schedule.sameActivity = true;
        schedule.splitActivity = enabled;
        schedule.splitActivityMinMembers = minimum;
        schedule.cones = partition::classifyCones(graph, 1, true);
        partition::coarsenGraph(graph, schedule, 1);
        partition::partitionGraph(graph, schedule, 1, guideModel);
        partition::orderGraph(graph, schedule, 1);
        const auto errors = partition::verifySchedule(graph, schedule, 1);
        require(errors.empty(), errors.empty() ? "" : errors.front());
        return schedule;
    };

    const auto disabled = run(false, model);
    const auto unsampled = run(true, guide::Model{});
    require(disabled.nodes.size() == 1 && unsampled.nodes.size() == 1 &&
                !disabled.partitionMetrics.splitActivity && !unsampled.partitionMetrics.splitActivity,
            "Activity splitting requires both the option and samples");
    const auto folded = run(true, model, 5);
    require(folded.nodes.size() == 1 && folded.partitionMetrics.splitActivity->accepted == 0,
            "The minimum size must fold undersized signature groups together");

    const auto enabled = run(true, model);
    const auto& metrics = enabled.partitionMetrics.splitActivity.value();
    require(metrics.positive == 1 && metrics.positiveMembers == 8, "Expected one profitable split");
    if (cyclicGroups) {
        require(metrics.rejectedCycles == 1 && metrics.accepted == 0 && enabled.nodes.size() == 1,
                "Alternating signatures along a dependency chain produce a cyclic split");
    } else {
        require(metrics.accepted == 1 && enabled.nodes.size() == 2, "Expected two signature groups");
        for (const auto& node : enabled.nodes) {
            require(node.members.size() == 4, "Expected four members in each split unit");
            const auto signature = model.need(node.members.front()).words;
            require(std::ranges::all_of(node.members, [&](core::OperationId operation) {
                return std::ranges::equal(model.need(operation).words, signature);
            }), "Expected identical signatures within each split unit");
        }
        fixture.writeRows(".need.signatures.bin", {127, 255, 127, 255, 127, 255, 127, 255});
        const auto overlapping = run(true, guide::GuideModelFixture::load(graph, fixture.prefix()));
        require(overlapping.nodes.size() == 1 && overlapping.partitionMetrics.splitActivity->positive == 0,
                "Extra unit entries must outweigh the small saving for overlapping signatures");
    }
}

class EvolutionFixture {
public:
    explicit EvolutionFixture(const core::Graph& graph) : graph_(graph)
    {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        directory_ = std::filesystem::temp_directory_path() / ("grhsim-booldiff-test-" + std::to_string(nonce));
        require(std::filesystem::create_directory(directory_), "Cannot create booldiff test directory");
    }

    ~EvolutionFixture()
    {
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }

    EvolutionFixture(const EvolutionFixture&) = delete;
    EvolutionFixture& operator=(const EvolutionFixture&) = delete;

    struct FieldSpec {
        std::string name;
        std::uint32_t width = 8;
        std::uint32_t leafCnt = 1;
        std::uint32_t leafBytes = 1;
        std::uint32_t isArr = 0;
        std::uint32_t margToggle = 0;
        std::uint32_t margNz = 0;
    };

    struct LeafWrite {
        std::uint32_t fieldIdx = 0;
        std::uint32_t leafIdx = 0;
        std::vector<std::uint8_t> bytes;
    };

    struct PhaseInput {
        std::uint64_t evalIdx = 0;
        std::array<std::uint64_t, 8> pi{};
        std::vector<LeafWrite> deltas;
    };

    struct BlockInput {
        std::uint64_t startEval = 0;
        std::uint8_t isVal = 0;
        std::vector<LeafWrite> initNz;
        std::vector<PhaseInput> phases;
    };

    std::filesystem::path writeTrace(std::string_view fileName, const std::vector<FieldSpec>& fields,
                                     std::uint32_t margPhases, const std::vector<BlockInput>& blocks) const
    {
        const auto path = directory_ / fileName;
        std::ofstream out(path, std::ios::binary);
        require(out.good(), "Cannot create Evolution trace");
        const auto writeRaw = [&](const void* ptr, std::size_t bytes) {
            out.write(reinterpret_cast<const char*>(ptr), static_cast<std::streamsize>(bytes));
        };
        out.write("EvoObs01", 8);
        const auto inputs = graph_.inputPorts();
        const std::uint32_t hdr[3] = {static_cast<std::uint32_t>(fields.size()),
            static_cast<std::uint32_t>(inputs.size()), static_cast<std::uint32_t>(blocks.size())};
        writeRaw(hdr, sizeof(hdr));
        for (const auto& port : inputs) {
            const std::uint32_t meta[2] = {static_cast<std::uint32_t>(port.name.size()),
                static_cast<std::uint32_t>(graph_.valueLogicalType(port.value).width)};
            writeRaw(meta, sizeof(meta));
            writeRaw(port.name.data(), port.name.size());
        }
        for (const auto& f : fields) {
            const std::uint32_t meta[5] = {
                static_cast<std::uint32_t>(f.name.size()), f.width, f.leafCnt, f.leafBytes, f.isArr,
            };
            writeRaw(meta, sizeof(meta));
            if (!f.name.empty())
                writeRaw(f.name.data(), f.name.size());
        }
        for (const auto& f : fields) {
            const double rate = margPhases ? double(f.margToggle) / margPhases : -1.0;
            writeRaw(&rate, sizeof(rate));
        }
        const std::vector<std::uint8_t> confidence(fields.size(), 100);
        writeRaw(confidence.data(), confidence.size());
        for (const auto& b : blocks) {
            const std::uint64_t bhdr[3] = {b.startEval, b.phases.size(), b.isVal};
            writeRaw(bhdr, sizeof(bhdr));
            const std::uint32_t nzCnt = static_cast<std::uint32_t>(b.initNz.size());
            writeRaw(&nzCnt, sizeof(nzCnt));
            for (const auto& r : b.initNz) {
                const std::uint32_t rh[3] = {r.fieldIdx, r.leafIdx, static_cast<std::uint32_t>(r.bytes.size())};
                writeRaw(rh, sizeof(rh));
                writeRaw(r.bytes.data(), r.bytes.size());
            }
            for (const auto& p : b.phases) {
                writeRaw(&p.evalIdx, sizeof(p.evalIdx));
                const std::uint32_t count = std::min<std::size_t>(inputs.size(), p.pi.size());
                writeRaw(&count, sizeof(count));
                for (std::uint32_t i = 0; i < count; ++i) {
                    writeRaw(&i, sizeof(i));
                    writeRaw(&p.pi[i], sizeof(p.pi[i]));
                }
                const std::uint32_t dCnt = static_cast<std::uint32_t>(p.deltas.size());
                writeRaw(&dCnt, sizeof(dCnt));
                for (const auto& d : p.deltas) {
                    const std::uint32_t dh[3] = {d.fieldIdx, d.leafIdx, static_cast<std::uint32_t>(d.bytes.size())};
                    writeRaw(dh, sizeof(dh));
                    writeRaw(d.bytes.data(), d.bytes.size());
                }
            }
        }
        out.close();
        require(out.good(), "Failed writing Evolution trace");
        return path;
    }

private:
    const core::Graph& graph_;
    std::filesystem::path directory_;
};

bool approx(double a, double b, double tol = 1e-5)
{
    return std::abs(a - b) <= tol;
}

void testBoolDiffCoreAndMultiWorkload()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType idx2{core::ValueType::Logic, 2, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType arr4x8{core::ValueType::Logic, 32, false, core::LogicDomain::TwoState, {4}};

    const auto input = [&](std::string_view name, const core::LogicalType& type) {
        const auto value = graph.createTemporaryValue(type);
        graph.bindInputPort(name, value);
        return value;
    };
    const auto op = [&](core::OperationKind kind, std::initializer_list<core::ValueId> operands,
                        const core::LogicalType& type) {
        const auto operation = graph.createTemporaryOperation(kind);
        for (const auto operand : operands)
            graph.addOperand(operation, operand);
        graph.addResult(operation, graph.createTemporaryValue(type));
        return operation;
    };
    const auto res = [&](core::OperationId operation) { return graph.opResults(operation).front(); };

    // PIs in positional order 0..4
    const auto clk = input("clock", bit);
    const auto rst = input("reset", bit);
    const auto data = input("data", byte);
    const auto guard = input("rare_guard", bit);
    const auto arrIdx = input("arr_idx", idx2);

    const auto constZeroOp = op(grh::op::constant, {}, byte);
    graph.setAttr(constZeroOp, "constValue", std::string("8'h00"));
    const auto constOneOp = op(grh::op::constant, {}, bit);
    graph.setAttr(constOneOp, "constValue", std::string("1'b1"));

    const auto edge = op(sim::op::edgeDetect, {clk}, bit);
    graph.setAttr(edge, "edge", std::string("posedge"));

    const auto regDecl = graph.createOperation(grh::op::registerDecl, graph.internSymbol("regA"));
    grh::setStateLogicalType(graph, regDecl, byte);
    const auto arrDecl = graph.createOperation(grh::op::registerDecl, graph.internSymbol("arrR"));
    grh::setStateLogicalType(graph, arrDecl, arr4x8);

    const auto regRead = op(grh::op::registerReadPort, {}, byte);
    graph.setAttr(regRead, "regSymbol", std::string("regA"));
    const auto arrRead = op(grh::op::registerReadArrayPort, {arrIdx}, byte);
    graph.setAttr(arrRead, "regSymbol", std::string("arrR"));

    // Reconvergence tests: data ^ data == 0 (wakes on every data toggle, 100% false wakeup!)
    const auto xorSelf = op(grh::op::bitXor, {data, data}, byte);
    const auto notData = op(grh::op::bitNot, {data}, byte);
    const auto andNotSelf = op(grh::op::bitAnd, {data, res(notData)}, byte);
    const auto addOp = op(grh::op::add, {res(regRead), data}, byte);
    const auto eqZero = op(grh::op::eq, {res(xorSelf), res(constZeroOp)}, bit);

    // Three muxes guarded by rare_guard so rare_guard is a strong ODC candidate.
    const auto mux1 = op(grh::op::mux, {guard, res(addOp), res(constZeroOp)}, byte);
    const auto mux2 = op(grh::op::mux, {guard, data, res(regRead)}, byte);
    const auto mux3 = op(grh::op::mux, {guard, res(arrRead), res(constZeroOp)}, byte);

    // Register writer gated by edgeDetect + rare_guard.
    const auto regWrite = graph.createTemporaryOperation(sim::op::registerWritePort);
    for (const auto operand : {res(edge), guard, res(addOp)})
        graph.addOperand(regWrite, operand);
    graph.setAttr(regWrite, "regSymbol", std::string("regA"));
    graph.setAttr(regWrite, "writerOrder", std::int64_t{0});

    // Outputs to keep all ops alive.
    graph.bindOutputPort("o1", res(mux1));
    graph.bindOutputPort("o2", res(mux2));
    graph.bindOutputPort("o3", res(mux3));
    graph.bindOutputPort("o4", res(andNotSelf));
    graph.bindOutputPort("o5", res(eqZero));

    const auto plane = graph.createOperation(grh::op::registerDecl, graph.internSymbol("lane0"));
    grh::setStateLogicalType(graph, plane, idx2);
    graph.setAttr(plane, "grhsim.bitplane.names", std::vector<std::string>{"lane0", "lane1"});

    // Build two synthetic traces with distinct activity rates + a validation block (ignored by default).
    const EvolutionFixture fx(graph);
    const std::vector<EvolutionFixture::FieldSpec> fields1{
        {"regA", 8, 1, 1, 0, 400, 2048},
        {"arrR", 32, 4, 1, 1, 100, 4096},
        {"lane0", 1, 1, 1, 0, 2048, 2048},
        {"lane1", 1, 1, 1, 0, 2048, 2048},
    };
    const std::vector<EvolutionFixture::FieldSpec> fields2{
        {"regA", 8, 1, 1, 0, 2000, 3000},
        {"arrR", 32, 4, 1, 1, 0, 4096},
        {"lane0", 1, 1, 1, 0, 2048, 2048},
        {"lane1", 1, 1, 1, 0, 2048, 2048},
    };

    auto makeBlock = [](std::uint64_t start, std::uint8_t isVal, bool fastData, bool toggleRegEvery8) {
        EvolutionFixture::BlockInput blk;
        blk.startEval = start;
        blk.isVal = isVal;
        blk.initNz.push_back({0, 0, {1}});
        blk.initNz.push_back({1, 2, {0x5a}});
        blk.phases.resize(64);
        for (std::uint32_t k = 0; k < 64; ++k) {
            auto& p = blk.phases[k];
            p.evalIdx = start + k;
            p.pi[0] = k & 1u; // clock alternates 0, 1, 0, 1...
            p.pi[1] = 0;      // reset = 0
            // fastData: toggles every phase (63/63 transitions); slow: toggles every 4 phases (15/63)
            p.pi[2] = fastData ? k : (k / 4);
            // rare_guard: asserted only at phase k == 1 (trueProb = 1/64 = 0.015625 <= 0.05)
            p.pi[3] = (k == 1) ? 1u : 0u;
            p.pi[4] = (k >= 32) ? 2u : 0u; // arr_idx toggles once at k=32
            if (k % 8 == 1) {
                const auto value = static_cast<std::uint8_t>(1 - ((k / 8) & 1));
                p.deltas.push_back({2, 0, {value}});
                p.deltas.push_back({3, 0, {value}});
            }
            if (toggleRegEvery8 && (k % 8 == 1)) {
                p.deltas.push_back({0, 0, {static_cast<std::uint8_t>(k + 2)}});
            }
        }
        return blk;
    };

    // Trace 1 (weight 0.75): 1 train block (fastData=true -> data toggles 63/63, regA toggles 8/64) + 1 val block
    const auto tr1 = fx.writeTrace("wl1.obs", fields1, 4096, {
        makeBlock(100, 0, true, true),
        makeBlock(500, 1, false, false), // held-out val block, must be skipped
    });
    // Trace 2 (weight 0.25): 1 train block (fastData=false -> data toggles 15/63, regA toggles 0/64)
    const auto tr2 = fx.writeTrace("wl2.obs", fields2, 4096, {
        makeBlock(200, 0, false, false),
    });

    core::SessionStore session;
    const std::string arg1 = "-evolution-observations=" + tr1.string() + ":0.75";
    guide::BoolDiffOptions traceOptions;
    traceOptions.traces = {{tr1, 0.75}, {tr2, 0.25}};
    traceOptions.sketchPhases = 64;
    guide::GuideModelFixture::publish(session, graph, guide::GuideModelFixture::buildBoolDiff(graph, traceOptions));
    const auto& model = core::requireSessionValue<guide::Model>(&session, guide::modelSessionKey(graph));

    require(model.source() == guide::ModelSource::BoolDiff, "Expected BoolDiff source");
    require(model.guideUse() == guide::GuideUse::PlacementOnly && model.placementOnly(),
            "BoolDiff must default to PlacementOnly");
    require(model.forStructuralPacking().sampleCount() == 0 && model.sampleCount() == 128,
            "PlacementOnly structural view must be empty while full model retains 128 samples");
    require(model.workloadCount() == 2 && model.supportsCloneInheritance(),
            "Expected 2 workloads and clone inheritance support");

    // Verify exact multi-workload toggleProb & maxToggleProb for `data` (63/63 in wl1, 15/63 in wl2).
    const double expectedDataBlend = 0.75 * 1.0 + 0.25 * (15.0 / 63.0);
    const double expectedDataMax = 1.0;
    const double expectedDataRob = 0.8 * expectedDataBlend + 0.2 * expectedDataMax;
    require(approx(model.toggleProb(data), expectedDataBlend), "Unexpected blended toggleProb for data");
    require(approx(model.maxToggleProb(data), expectedDataMax), "Unexpected maxToggleProb for data");
    require(approx(model.robustToggleProb(data), expectedDataRob), "Unexpected robustToggleProb for data");

    // Reconvergence check: xorSelf (data ^ data) and andNotSelf (data & ~data) MUST have 0 toggleProb!
    require(model.toggleProb(res(xorSelf)) == 0.0 && model.trueProb(res(xorSelf)) == 0.0,
            "Reconvergent x ^ x must have zero truth and zero toggle");
    require(model.toggleProb(res(andNotSelf)) == 0.0 && model.trueProb(res(andNotSelf)) == 0.0,
            "Reconvergent x & ~x must have zero truth and zero toggle");
    require(approx(model.trueProb(res(eqZero)), 1.0) && model.toggleProb(res(eqZero)) == 0.0,
            "(x ^ x) == 0 must be identically true with zero toggle");
    require(approx(model.wakeProb(xorSelf), expectedDataBlend) &&
                approx(model.falseWakeupProb(xorSelf), expectedDataBlend),
            "x ^ x must wake on data toggles with 100% false-wakeup probability");

    // Constant boundary weight MUST be 0; non-constant boundary weight matches unified formula + fanout factor.
    require(model.isConstantValue(res(constZeroOp)) && model.calibratedBoundaryWeight(res(constZeroOp), 10) == 0,
            "Constant boundary weight must be 0");
    const auto baseDataW = static_cast<std::uint64_t>(std::llround(std::max(1.0, std::round(1000.0 * expectedDataRob))));
    require(model.calibratedBoundaryWeight(data, 0, false) == baseDataW,
            "Boundary weight without fanout factor mismatch");
    const double fFactor = 1.0 + 0.25 * std::min(8.0, std::log2(1.0 + 15.0));
    const auto fanDataW = static_cast<std::uint64_t>(std::llround(static_cast<double>(baseDataW) * fFactor));
    require(model.calibratedBoundaryWeight(data, 15, true) == fanDataW,
            "Boundary weight with fanout factor mismatch");

    require(approx(model.stateChangeProb(plane), 8.0 / 64.0),
            "Synchronous packed lanes must count once per phase, regardless of scalar marginals");
    require(approx(model.stateToggleRatePerCycle(plane), 0.25),
            "Packed per-cycle toggle rate must use the same empirical union");

    // State change prob: 0.7 * marginal + 0.3 * sketch, blended across workloads.
    const double regWl1 = 0.7 * (400.0 / 4096.0) + 0.3 * (8.0 / 64.0);
    const double regWl2 = 0.7 * (2000.0 / 4096.0) + 0.3 * 0.0;
    const double expectedRegC = 0.75 * regWl1 + 0.25 * regWl2;
    require(approx(model.stateChangeProb(regDecl), expectedRegC, 1e-4),
            "State change prob blend (0.7 marginal + 0.3 sketch) mismatch");
    const auto expectedStateW = static_cast<std::uint64_t>(std::llround(20.0 + 1000.0 * expectedRegC));
    require(model.calibratedStateWeight(regDecl) == expectedStateW, "Calibrated state weight mismatch");

    // Supernode calibrated weight: cold node (only constZeroOp, p=0) hits 2% floor vs hot node (xorSelf).
    const core::OperationId coldMembers[]{constZeroOp};
    require(model.supernodeWakeProb(coldMembers) == 0.0, "Constant supernode must have 0 wake prob");
    require(model.calibratedNodeWeight(100000, coldMembers) == 2000,
            "Ice-cold 100k supernode must be floored to 2% (2000)");
    const core::OperationId hotMembers[]{xorSelf, notData};
    require(approx(model.supernodeWakeProb(hotMembers), expectedDataBlend),
            "Supernode bit-parallel union wake prob mismatch");

    // Array read verification: arrR[2] == 0x5a, arrR[0] == 0x00, arrIdx switches 0->2 at k=32 (1 transition / 63).
    require(approx(model.toggleProb(res(arrRead)), 1.0 / 63.0),
            "Array registerReadArrayPort must reflect exact indexed leaf transition");

    // ODC guard ranking: rare_guard (q = 1/64 = 0.015625 <= 0.05) drives 3 muxes + 1 write -> ranked #1.
    const auto guards = model.rankOdcGuards(graph, 10, 0.05);
    require(!guards.empty() && guards.front().signal == guard &&
                guards.front().muxUses == 3 && guards.front().writeUses == 1 &&
                guards.front().estimatedSaving > 0.0,
            "rare_guard must rank as top ODC guard with 3 mux + 1 write uses");

    // Event folding on BoolDiff (in-memory stateChanges + disjoint per-block windows).
    const auto cones = partition::classifyCones(graph, 1, false, guide::Model{}, true);
    const auto events = partition::analyzeEvents(graph, cones);
    auto folded = model;
    std::vector<core::OperationId> computeUnits;
    for (const auto opId : {regRead, arrRead, xorSelf, notData, andNotSelf, addOp, eqZero, mux1, mux2, mux3, regWrite}) {
        if (events.find(opId) != nullptr)
            computeUnits.push_back(opId);
    }
    require(!computeUnits.empty(), "Expected at least regRead/addOp/regWrite in compute cones");
    guide::foldEventNeeds(folded, graph, events, computeUnits);
    require(folded.wakeProb(regRead) > 0.0, "Folded regRead must wake from in-memory BoolDiff state changes");

    // Clone inheritance + invalidateEventNeeds + COW isolation.
    const auto cloneOp = op(grh::op::bitXor, {data, data}, byte);
    auto cloned = folded;
    guide::inheritClonedRecords(cloned, xorSelf, cloneOp, res(xorSelf), res(cloneOp));
    require(approx(cloned.wakeProb(cloneOp), folded.wakeProb(xorSelf)) &&
                approx(cloned.falseWakeupProb(cloneOp), folded.falseWakeupProb(xorSelf)) &&
                cloned.toggleProb(res(cloneOp)) == 0.0 &&
                cloned.hasOperationRecord(cloneOp) && cloned.hasValueRecord(res(cloneOp)),
            "BoolDiff clone must inherit exact scalar and bitset records");
    require(!folded.hasOperationRecord(cloneOp), "COW clone inheritance must not mutate original model");
    guide::invalidateEventNeeds(cloned);
    require(approx(cloned.wakeProb(xorSelf), expectedDataBlend), "invalidateEventNeeds must fall back to local opF");

    // End-to-end PlacementOnly integration: grhsim-partition-cones + grhsim-partition-merge
    // with -partition-mode=event-two-layer -epsilon=0.1 -capacity=64 MUST succeed without
    // collapsing structural supernodes AND wire BoolDiff weights into planMTasks().
    {
        graph.setMetadata("grhsim.simplify.imported", true);
        graph.setMetadata("grhsim.model", std::string("event-staged"));
        auto runPass = [&](std::string_view name, std::span<const std::string_view> args) {
            core::PassManagerOptions pmOpts;
            pmOpts.session = &session;
            core::PassManager manager(pmOpts);
            std::string passErr;
            auto pass = transform::makePass(name, args, passErr);
            require(pass != nullptr, passErr);
            manager.addPass(std::move(pass));
            core::PassDiagnostics diags;
            const auto resPass = manager.run(design, diags);
            require(resPass.success, diags.messages().empty() ? "Partition pass failed"
                                                              : diags.messages().front().message);
        };
        const std::string_view conesArgs[]{"-in-memory", "-threads=16", "-partition-mode=event-two-layer"};
        const std::string_view coarsenArgs[]{"-in-memory", "-threads=16"};
        const std::string_view mergeArgs[]{"-in-memory", "-threads=16", "-partition-mode=event-two-layer",
                                           "-capacity=64", "-epsilon=0.1", "-sim-threads=16"};
        runPass("grhsim-partition-cones", conesArgs);
        runPass("grhsim-partition-coarsen", coarsenArgs);
        runPass("grhsim-partition-merge", mergeArgs);
    }

    // Wave 2E: verify threads=1 vs threads=4 bit-for-bit determinism, expectedCost, batch APIs, and hot-cone ranking.
    {
        guide::BoolDiffOptions opts1;
        opts1.traces = {{tr1, 0.75}, {tr2, 0.25}};
        opts1.sketchPhases = 64;
        opts1.threads = 1;
        guide::BoolDiffOptions opts4 = opts1;
        opts4.threads = 4;
        const auto m1 = guide::GuideModelFixture::buildBoolDiff(graph, opts1);
        const auto m4 = guide::GuideModelFixture::buildBoolDiff(graph, opts4);
        for (const auto v : {data, guard, res(xorSelf), res(addOp), res(arrRead)}) {
            require(std::ranges::equal(m1.chg(v).words, m4.chg(v).words) &&
                        std::ranges::equal(m1.tru(v).words, m4.tru(v).words) &&
                        m1.toggleProb(v) == m4.toggleProb(v) && m1.trueProb(v) == m4.trueProb(v),
                    "Multi-threaded BoolDiff must be bit-for-bit deterministic");
        }
        for (const auto o : {xorSelf, addOp, mux1, regRead, regWrite}) {
            require(std::ranges::equal(m1.need(o).words, m4.need(o).words) &&
                        m1.wakeProb(o) == m4.wakeProb(o) &&
                        m1.falseWakeupProb(o) == m4.falseWakeupProb(o),
                    "Multi-threaded BoolDiff op records must be bit-for-bit deterministic");
        }
        require(approx(m4.falseWakeupRate(xorSelf), 1.0), "x ^ x must have 100% false-wakeup rate");
        require(m4.expectedOpCost(xorSelf) > 0.0, "Expected positive expectedOpCost for active op");
        const auto coldSummary = m4.summarizeNode(100000, coldMembers);
        require(coldSummary.wakeRobust == 0.0 && approx(coldSummary.expectedCost, 4.0) &&
                    coldSummary.balancedWeight == 2000,
                "NodeActivitySummary cold node mismatch");
        const auto hotSummary = m4.summarizeNode(1000, hotMembers);
        require(approx(hotSummary.expectedCost, m4.expectedNodeCost(1000, hotMembers)) &&
                    hotSummary.expectedCost > coldSummary.expectedCost,
                "NodeActivitySummary hot node mismatch");

        // Batch queries
        const core::ValueId qVals[]{data, guard, res(xorSelf)};
        double trueOut[3]{}, togOut[3]{};
        m4.batchTrueProb(qVals, trueOut);
        m4.batchToggleProb(qVals, togOut);
        for (int i = 0; i < 3; ++i) {
            require(trueOut[i] == m4.trueProb(qVals[i]) && togOut[i] == m4.toggleProb(qVals[i]),
                    "Batch query mismatch");
        }
        const core::ValueId gSigs[]{guard, res(constOneOp)};
        const auto batchGuards = m4.batchOdcGuardScores(graph, gSigs);
        require(batchGuards.size() == 2 && batchGuards[0].estimatedSaving > 0.0 &&
                    batchGuards[1].estimatedSaving == 0.0,
                "batchOdcGuardScores mismatch");

        // Hot supernode ranking
        const std::uint64_t costs[]{100000, 1000};
        const std::uint32_t offs[]{0, 1, 3};
        const core::OperationId flatOps[]{constZeroOp, xorSelf, notData};
        const auto hot = m4.rankHotSupernodes(costs, offs, flatOps, 2);
        require(hot.size() == 2 && hot[0].nodeIndex == 1 && hot[1].nodeIndex == 0 &&
                    hot[0].expectedCost > hot[1].expectedCost,
                "Hot supernode ranking must rank active node above ice-cold 100k node");
    }

    // CLI error checks: invalid combinations must be rejected cleanly.
    std::string err;
    const std::string_view missingTrace[]{"-source=bool-diff"};
    require(transform::makePass("grhsim-guide", missingTrace, err) == nullptr,
            "bool-diff without -evolution-observations must fail");
    const std::string_view badMix[]{"-source=predefined", arg1};
    require(transform::makePass("grhsim-guide", badMix, err) == nullptr,
            "predefined with -evolution-observations must fail");
}

void testBoolDiffTailBitMasking()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const auto x = graph.createTemporaryValue(bit);
    graph.bindInputPort("x", x);
    const auto inv = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(inv, x);
    const auto y = graph.createTemporaryValue(bit);
    graph.addResult(inv, y);
    graph.bindOutputPort("y", y);

    const EvolutionFixture fx(graph);
    const auto makeToggleBlock = [](std::uint32_t len, std::uint64_t start) {
        EvolutionFixture::BlockInput blk;
        blk.startEval = start;
        blk.phases.resize(len);
        for (std::uint32_t k = 0; k < len; ++k) {
            blk.phases[k].evalIdx = start + k;
            blk.phases[k].pi[0] = k & 1u; // alternates every phase
        }
        return blk;
    };

    // Test K = 1, 63, 64, 65 (64 + 1)
    for (const std::size_t kLen : {std::size_t{1}, std::size_t{63}, std::size_t{64}, std::size_t{65}}) {
        std::vector<EvolutionFixture::BlockInput> blocks;
        if (kLen <= 64) {
            blocks.push_back(makeToggleBlock(static_cast<std::uint32_t>(kLen), 0));
        } else {
            blocks.push_back(makeToggleBlock(64, 0));
            blocks.push_back(makeToggleBlock(static_cast<std::uint32_t>(kLen - 64), 100));
        }
        const auto path = fx.writeTrace("k" + std::to_string(kLen) + ".obs", {}, 0, blocks);
        guide::BoolDiffOptions opts;
        opts.traces.push_back({path, 1.0});
        opts.sketchPhases = 0;
        const auto model = guide::GuideModelFixture::buildBoolDiff(graph, opts);
        require(model.sampleCount() == kLen, "Unexpected sampleCount for K=" + std::to_string(kLen));
        const std::size_t expectedTrans = (kLen <= 64) ? (kLen - 1) : 63;
        require(guide::count(model.chg(x)) == expectedTrans && guide::count(model.chg(y)) == expectedTrans,
                "Tail-bit masking mismatch for K=" + std::to_string(kLen));
        if (expectedTrans > 0) {
            require(approx(model.toggleProb(y), 1.0), "Expected toggleProb == 1.0 for alternating signal");
        } else {
            require(model.toggleProb(y) == 0.0, "Single-phase block has zero transitions");
        }
    }
}

void testComputeDynamicLevels()
{
    // Diamond DAG: 0 -> {1, 2} -> 3; weights [10, 50, 20, 15]
    // Zero-latency CP: 0 -> 1 -> 3 = 10 + 50 + 15 = 75.
    // With latency 40 on edge 0->2: path 0->2->3 = 10 + 40 + 20 + 15 = 85!
    const std::uint64_t w[]{10, 50, 20, 15};
    const std::uint32_t off[]{0, 2, 3, 4, 4};
    const std::uint32_t tgt[]{1, 2, 3, 3};
    const auto zeroLat = guide::computeDynamicLevels(w, off, tgt);
    require(zeroLat.totalCost == 95 && zeroLat.criticalPathCost == 75, "Zero-latency CP mismatch");
    require(zeroLat.bLevel[0] == 75 && zeroLat.bLevel[1] == 65 && zeroLat.bLevel[2] == 35 && zeroLat.bLevel[3] == 15,
            "Zero-latency bLevel mismatch");
    require(zeroLat.tLevel[0] == 0 && zeroLat.tLevel[1] == 10 && zeroLat.tLevel[2] == 10 && zeroLat.tLevel[3] == 60,
            "Zero-latency tLevel mismatch");
    require(zeroLat.criticalPathNodes.size() == 3 && zeroLat.criticalPathNodes[0] == 0 &&
                zeroLat.criticalPathNodes[1] == 1 && zeroLat.criticalPathNodes[2] == 3,
            "Zero-latency CP witness mismatch");

    const std::uint64_t lat[]{0, 40, 0, 0};
    const auto withLat = guide::computeDynamicLevels(w, off, tgt, lat);
    require(withLat.criticalPathCost == 85 && withLat.bLevel[0] == 85 && withLat.tLevel[2] == 50 &&
                withLat.tLevel[3] == 70 && withLat.criticalPathNodes[1] == 2,
            "Latency-aware bLevel/CP mismatch");
}

void testRdtscWeightsAndBlending()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};

    const auto clk = graph.createValue(graph.internSymbol("clock"), bit);
    const auto data = graph.createValue(graph.internSymbol("data"), byte);
    graph.bindInputPort("clock", clk);
    graph.bindInputPort("data", data);

    const auto regA = graph.createOperation(grh::op::registerDecl, graph.internSymbol("core$regA"));
    graph.setAttr(regA, "width", std::int64_t{8});
    graph.setAttr(regA, "isSigned", false);
    const auto regB = graph.createOperation(grh::op::registerDecl, graph.internSymbol("core$regB"));
    graph.setAttr(regB, "width", std::int64_t{8});
    graph.setAttr(regB, "isSigned", false);

    // Two writers to regA (verify exact conservation: 1000 ticks splits 500 + 500).
    const auto wrA1 = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.addOperand(wrA1, clk);
    graph.addOperand(wrA1, clk);
    graph.addOperand(wrA1, data);
    graph.setAttr(wrA1, "regSymbol", std::string("core$regA"));
    graph.setAttr(wrA1, "writerOrder", std::int64_t{0});
    const auto wrA2 = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.addOperand(wrA2, clk);
    graph.addOperand(wrA2, clk);
    graph.addOperand(wrA2, data);
    graph.setAttr(wrA2, "regSymbol", std::string("core$regA"));
    graph.setAttr(wrA2, "writerOrder", std::int64_t{1});

    // Two readers of regB (verify pass-invariant R key conservation: 600 ticks -> 300 + 300).
    const auto rdB1 = graph.createTemporaryOperation(grh::op::registerReadPort);
    graph.setAttr(rdB1, "regSymbol", std::string("core$regB"));
    const auto rdB1Val = graph.createTemporaryValue(byte);
    graph.addResult(rdB1, rdB1Val);
    graph.bindOutputPort("out_rdb1", rdB1Val);

    const auto rdB2 = graph.createTemporaryOperation(grh::op::registerReadPort);
    graph.setAttr(rdB2, "regSymbol", std::string("core$regB"));
    const auto rdB2Val = graph.createTemporaryValue(byte);
    graph.addResult(rdB2, rdB2Val);
    graph.bindOutputPort("out_rdb2", rdB2Val);

    // One writer to regB (unmeasured -> falls back to auto-scaled model weight).
    const auto wrB = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.addOperand(wrB, clk);
    graph.addOperand(wrB, clk);
    graph.addOperand(wrB, data);
    graph.setAttr(wrB, "regSymbol", std::string("core$regB"));
    graph.setAttr(wrB, "writerOrder", std::int64_t{0});

    // Named DPI call (matched by $-suffix) + named value (V) + indexed local (I).
    const auto dpiImp = graph.createOperation(grh::op::dpicImport, graph.internSymbol("sub$topdown_iq_dpic"));
    (void)dpiImp;
    const auto dpiCall = graph.createTemporaryOperation(sim::op::dpicCall);
    graph.addOperand(dpiCall, clk);
    graph.addOperand(dpiCall, data);
    graph.setAttr(dpiCall, "targetImportSymbol", std::string("sub$topdown_iq_dpic"));
    graph.setAttr(dpiCall, "procKind", std::string("comb"));
    graph.setAttr(dpiCall, "hasTiming", false);
    graph.setAttr(dpiCall, "eventDriven", false);

    const auto symOp = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(symOp, data);
    const auto symVal = graph.createValue(graph.internSymbol("hot$comb_val"), byte);
    graph.addResult(symOp, symVal);
    graph.bindOutputPort("out_sym", symVal);

    const auto idxOp = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(idxOp, symVal);
    const auto idxVal = graph.createTemporaryValue(byte);
    graph.addResult(idxOp, idxVal);
    graph.bindOutputPort("out_idx", idxVal);

    const SampleFixture fx;
    const auto tsvPath = fx.prefix().parent_path() / "rdtsc.tsv";
    {
        std::ofstream out(tsvPath);
        out << "# test weights\n";
        out << "kind\tkey\tticks\n";
        out << "S\tcore$regA\t1000.0\n";
        out << "R\tcore$regB\t600.0\n";
        out << "D\ttopdown_iq_dpic\t10899.0\n";
        out << "V\thot$comb_val\t250.0\n";
        out << "I\t" << idxVal.index << "\t400.0\n";
    }

    auto model = guide::buildPredefinedModel(graph);
    guide::GuideModelFixture::loadTicks(model, graph, tsvPath);

    require(model.hasRdtscWeights(), "Expected RDTSC weights to be loaded");
    require(approx(model.rdtscTicks(wrA1), 500.0) && approx(model.rdtscTicks(wrA2), 500.0),
            "Multi-port state RDTSC ticks must conserve total (1000 -> 500 + 500)");
    require(approx(model.rdtscTicks(rdB1), 300.0) && approx(model.rdtscTicks(rdB2), 300.0),
            "Read-state (R) RDTSC ticks must conserve total (600 -> 300 + 300)");
    require(approx(model.rdtscTicks(dpiCall), 10899.0), "DPI $-suffix RDTSC match failed");
    require(approx(model.rdtscTicks(symOp), 250.0), "Value-symbol RDTSC match failed");
    require(approx(model.rdtscTicks(idxOp), 400.0), "Value-index RDTSC match failed");
    require(model.rdtscTicks(wrB) == 0.0, "Unmeasured op must report 0 rdtscTicks");

    const core::OperationId dpiNode[]{dpiCall};
    const core::OperationId unmeasNode[]{wrB};
    const auto dpiW = model.calibratedNodeWeight(50, dpiNode);
    const auto unmeasW = model.calibratedNodeWeight(50, unmeasNode);
    require(dpiW > 9000 && dpiW > unmeasW * 5, "Heavy RDTSC DPI must vastly outweigh unmeasured node");
    require(unmeasW <= 120, "Unmeasured node must NOT be inflated by anchor-only scale (expected <= 2x static)");

    // Verify COW clone inheritance strictly conserves opRdtscTicks (250 -> 125 + 125).
    const auto cloneOp = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(cloneOp, data);
    const auto cloneVal = graph.createTemporaryValue(byte);
    graph.addResult(cloneOp, cloneVal);
    auto cloned = model;
    guide::inheritClonedRecords(cloned, symOp, cloneOp, symVal, cloneVal);
    require(approx(cloned.rdtscTicks(symOp), 125.0) && approx(cloned.rdtscTicks(cloneOp), 125.0) &&
                approx(model.rdtscTicks(symOp), 250.0) && model.rdtscTicks(cloneOp) == 0.0,
            "COW clone inheritance must conserve opRdtscTicks without mutating original");

    // Verify CLI error check: -rdtsc-blend without -rdtsc-weights must fail.
    std::string err;
    const std::string_view badBlend[]{"-source=predefined", "-rdtsc-blend=0.5"};
    require(transform::makePass("grhsim-guide", badBlend, err) == nullptr,
            "-rdtsc-blend without -rdtsc-weights must fail");
    const std::string_view badScenBlend[]{"-source=predefined", "-scenario-blend=0.5"};
    require(transform::makePass("grhsim-guide", badScenBlend, err) == nullptr,
            "-scenario-blend without -scenario-weights must fail");

    // Wave 4.1: verify -scenario-weights=PATH (K=3 across 3 workloads), multi-port conservation,
    // unmeasured fallback, and COW clone mass conservation!
    const auto scenPath = fx.prefix().parent_path() / "scenarios.tsv";
    {
        std::ofstream out(scenPath);
        out << "#scenarios 3 coremark microbench linux50k\n";
        out << "S\tcore$regA\t1000,2000,3000\n";
        out << "R\tcore$regB\t600,0,1200\n";
        out << "D\ttopdown_iq_dpic\t8000,5000,9000\n";
        out << "V\thot$comb_val\t200,400,600\n";
    }
    auto smodel = guide::buildPredefinedModel(graph);
    guide::GuideModelFixture::loadScenarios(smodel, graph, scenPath, 1.0, false);

    require(smodel.scenarioCount() == 3 && smodel.scenarioWorkloads().size() == 3 &&
                smodel.scenarioWorkloads()[0] == "coremark" &&
                smodel.scenarioWorkloads()[1] == "microbench" &&
                smodel.scenarioWorkloads()[2] == "linux50k",
            "Scenario header/workloads mismatch");
    require(smodel.hasRdtscWeights() && approx(smodel.rdtscTicks(wrA1), 1000.0),
            "Scenario loader must seed scalar opRdtscTicks from scenario means when standalone");

    std::uint64_t outS[3]{};
    const core::OperationId wrA1Node[]{wrA1};
    require(smodel.nodeScenarioWeights(20, wrA1Node, outS) == 3 &&
                outS[0] == 500 && outS[1] == 1000 && outS[2] == 1500,
            "Multi-port state scenario weights must conserve per-scenario totals");
    const core::OperationId rdB1Node[]{rdB1};
    require(smodel.nodeScenarioWeights(20, rdB1Node, outS) == 3 &&
                outS[0] == 300 && outS[1] == 1 && outS[2] == 600,
            "Read-state (R) scenario weights must conserve totals and floor zeros to 1");
    const core::OperationId unmeasSNode[]{wrB};
    const auto fb = smodel.calibratedNodeWeight(50, unmeasSNode);
    require(smodel.nodeScenarioWeights(50, unmeasSNode, outS) == 3 &&
                outS[0] == fb && outS[1] == fb && outS[2] == fb,
            "Unmeasured node must fall back to calibratedNodeWeight across all scenarios");

    // Verify COW clone conservation on scenario vectors (symOp [200,400,600] -> [100,200,300] each).
    auto scloned = smodel;
    guide::inheritClonedRecords(scloned, symOp, cloneOp, symVal, cloneVal);
    const core::OperationId symNode[]{symOp};
    const core::OperationId clNode[]{cloneOp};
    std::uint64_t origOut[3]{}, clOut[3]{}, unmutOut[3]{};
    require(scloned.nodeScenarioWeights(10, symNode, origOut) == 3 &&
                scloned.nodeScenarioWeights(10, clNode, clOut) == 3 &&
                smodel.nodeScenarioWeights(10, symNode, unmutOut) == 3 &&
                origOut[0] == 100 && origOut[1] == 200 && origOut[2] == 300 &&
                clOut[0] == 100 && clOut[1] == 200 && clOut[2] == 300 &&
                unmutOut[0] == 200 && unmutOut[1] == 400 && unmutOut[2] == 600,
            "COW clone inheritance must conserve scenario vectors without mutating original");
}

void testWave5PhaseConditionalAndPortableScenarios()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType wide128{core::ValueType::Logic, 128, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType arr4x32{core::ValueType::Logic, 32, false, core::LogicDomain::TwoState, {4}};

    const auto mkIn = [&](std::string_view name, core::LogicalType ty) {
        const auto v = graph.createValue(graph.internSymbol(name), ty);
        graph.bindInputPort(name, v);
        return v;
    };
    const auto clk = mkIn("clock", bit);
    const auto rst = mkIn("reset", bit);
    const auto din = mkIn("din", byte);

    // P0.13 Counterexample (v117104): constant 128'h0 -> assign(scalar->array[4]) -> assign(array[4]->scalar).
    // Even with primary clock toggling on every phase, array-to-scalar MUST NEVER alias clock plane 0!
    const auto constZero128Op = graph.createTemporaryOperation(grh::op::constant);
    graph.setAttr(constZero128Op, "constValue", std::string("128'h0"));
    const auto constZero128 = graph.createTemporaryValue(wide128);
    graph.addResult(constZero128Op, constZero128);

    const auto toArrOp = graph.createTemporaryOperation(grh::op::assign);
    graph.addOperand(toArrOp, constZero128);
    const auto arrVal = graph.createTemporaryValue(arr4x32);
    graph.addResult(toArrOp, arrVal);

    const auto fromArrOp = graph.createTemporaryOperation(grh::op::assign);
    graph.addOperand(fromArrOp, arrVal);
    const auto scalarFromArr = graph.createTemporaryValue(wide128);
    graph.addResult(fromArrOp, scalarFromArr);
    graph.bindOutputPort("out_arr_scalar", scalarFromArr);

    // Posedge and negedge detectors on primary clock to verify phase-conditional rising vs falling separation.
    const auto posDetOp = graph.createTemporaryOperation(sim::op::edgeDetect);
    graph.addOperand(posDetOp, clk);
    graph.setAttr(posDetOp, "edge", std::string("posedge"));
    const auto posPulse = graph.createTemporaryValue(bit);
    graph.addResult(posDetOp, posPulse);

    const auto negDetOp = graph.createTemporaryOperation(sim::op::edgeDetect);
    graph.addOperand(negDetOp, clk);
    graph.setAttr(negDetOp, "edge", std::string("negedge"));
    const auto negPulse = graph.createTemporaryValue(bit);
    graph.addResult(negDetOp, negPulse);

    const auto regPos = graph.createOperation(grh::op::registerDecl, graph.internSymbol("core$reg_pos"));
    graph.setAttr(regPos, "width", std::int64_t{8});
    graph.setAttr(regPos, "isSigned", false);
    const auto wrPos = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.addOperand(wrPos, posPulse);
    graph.addOperand(wrPos, din); // en
    graph.addOperand(wrPos, din); // data
    graph.setAttr(wrPos, "regSymbol", std::string("core$reg_pos"));

    const auto regNeg = graph.createOperation(grh::op::registerDecl, graph.internSymbol("core$reg_neg"));
    graph.setAttr(regNeg, "width", std::int64_t{8});
    graph.setAttr(regNeg, "isSigned", false);
    const auto wrNeg = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.addOperand(wrNeg, negPulse);
    graph.addOperand(wrNeg, din);
    graph.addOperand(wrNeg, din);
    graph.setAttr(wrNeg, "regSymbol", std::string("core$reg_neg"));

    // Pure combinational op & wide mul to verify Zen-4 cost scaling.
    const auto combOp = graph.createTemporaryOperation(grh::op::bitXor);
    graph.addOperand(combOp, din);
    graph.addOperand(combOp, rst);
    const auto combVal = graph.createTemporaryValue(byte);
    graph.addResult(combOp, combVal);
    graph.bindOutputPort("out_comb", combVal);

    const auto mulOp = graph.createTemporaryOperation(grh::op::mul);
    graph.addOperand(mulOp, scalarFromArr);
    graph.addOperand(mulOp, scalarFromArr);
    const auto mulVal = graph.createTemporaryValue(wide128);
    graph.addResult(mulOp, mulVal);
    graph.bindOutputPort("out_mul", mulVal);

    // Build two 64-phase Evolution traces (alternating clock 0,1,0,1 -> 32 rising, 31 falling in lanes 1..63).
    const EvolutionFixture fx(graph);
    const std::vector<EvolutionFixture::FieldSpec> fields{
        {"core$reg_pos", 8, 1, 1, 0, 500, 500},
        {"core$reg_neg", 8, 1, 1, 0, 50, 50},
    };
    const auto makeBlock = [](std::uint64_t start, bool denseData) {
        EvolutionFixture::BlockInput blk;
        blk.startEval = start;
        blk.isVal = 0;
        blk.phases.resize(64);
        for (std::uint32_t k = 0; k < 64; ++k) {
            auto& p = blk.phases[k];
            p.evalIdx = start + k;
            p.pi[0] = k & 1u; // clock: k=1,3,5..63 are rising (32), k=2,4..62 are falling (31)
            p.pi[1] = 0;
            p.pi[2] = denseData ? (k + 1) : (k / 8);
            if (k & 1u)
                p.deltas.push_back({0, 0, {static_cast<std::uint8_t>(k)}});
        }
        return blk;
    };
    const auto tr1 = fx.writeTrace("coremark.obs", fields, 4096, {makeBlock(100, true)});
    const auto tr2 = fx.writeTrace("microbench.obs", fields, 4096, {makeBlock(200, false)});

    guide::BoolDiffOptions portable;
    portable.traces = {{tr1, 0.75}, {tr2, 0.25}};
    portable.sketchPhases = 64;
    portable.targetTopology = guide::TargetTopology::forThreads(8);
    portable.portableScenarios = 16;
    const auto m8 = guide::GuideModelFixture::buildBoolDiff(graph, portable);

    // P0.13 assertions: zero clock-plane aliasing on constant -> array -> scalar!
    require(m8.toggleProb(scalarFromArr) == 0.0 && m8.maxToggleProb(scalarFromArr) == 0.0 &&
                m8.trueProb(scalarFromArr) == 0.0,
            "P0.13 regression: constant -> array -> scalar must have EXACT 0.0 toggleProb (no clock-plane alias)");
    require(guide::count(m8.risingPhaseMask()) == 64 && guide::count(m8.fallingPhaseMask()) == 62,
            "Expected 32 rising & 31 falling transitions per 64-phase block (x2 blocks)");
    require(m8.isOperationModeled(combOp) && m8.isOperationModeled(fromArrOp),
            "Standard modeled ops must report isOperationModeled() == true");

    // Phase-conditional separation: in wl2 din=k/8 changes at k=8,16,24,32,40,48,56 (7 falling edges).
    // Posedge writer carries those 7 changes to k=9,17..57 -> 7/32 in wl2, 1.0 in wl1; 0.0 on falling!
    // Negedge writer catches those 7 changes immediately -> 7/31 in wl2, 1.0 in wl1; 0.0 on rising!
    const core::OperationId posNode[]{wrPos};
    const core::OperationId negNode[]{wrNeg};
    const auto posSum = m8.phaseConditionalSummary(posNode);
    const auto negSum = m8.phaseConditionalSummary(negNode);
    require(approx(posSum.wakeRising, 0.75 * 1.0 + 0.25 * (7.0 / 32.0), 1e-4) &&
                approx(posSum.wakeMaxRising, 1.0, 1e-4) && posSum.wakeFalling == 0.0,
            "Posedge writer must match exact rising wake prob and 0.0 falling wake prob");
    require(approx(negSum.wakeFalling, 0.75 * 1.0 + 0.25 * (7.0 / 31.0), 1e-4) && negSum.wakeRising == 0.0,
            "Negedge writer must match exact falling wake prob and 0.0 rising wake prob");

    // P0.15 assertions: 64T external TSV was blocked on 8T, portable K=16 scenarios built instead!
    require(m8.targetTopology().isSingleCcd() && m8.hasPortableScenarios() && m8.scenarioCount() == 16,
            "Single-CCD 8T build must produce K=16 portable scenarios");
    require(m8.scenarioWorkloadWeights().size() == 16, "Expected explicit per-scenario workload weights");
    double wSum = 0.0;
    for (const double w : m8.scenarioWorkloadWeights())
        wSum += w;
    require(approx(wSum, 1.0, 1e-6), "Portable scenario workload weights must sum to 1.0");

    // Zen-4 cost basis: 128b mul must vastly exceed 8b xor!
    require(m8.zen4OpBodyTicks(mulOp) > m8.zen4OpBodyTicks(combOp) * 10.0,
            "Zen-4 cost basis must price 128b mul significantly above 8b xor");

    // Wave 5.1 P1.01/P1.02: pure local body work MUST satisfy localBody8 == localBody64!
    // Topology differences enter strictly through explicit edge latency & physical activation costs.
    const auto act8 = m8.estimateActivationCost(0.5, 64, 4);
    auto m64 = m8;
    m64.setTargetTopology(guide::TargetTopology::forThreads(64, 8));
    const auto act64 = m64.estimateActivationCost(0.5, 64, 4);
    require(act8.remoteCcdCount == 0 && act64.remoteCcdCount == 4 && act64.expectedTicks > act8.expectedTicks * 1.5,
            "64T cross-CCD activation cost must exceed single-CCD 8T activation cost");

    std::uint64_t sc8[16]{}, sc64[16]{};
    const core::OperationId hotComb[]{combOp, wrPos};
    require(m8.nodeScenarioWeights(20, hotComb, sc8) == 16 &&
                m64.nodeScenarioWeights(20, hotComb, sc64) == 16,
            "Portable nodeScenarioWeights must return K=16 scenarios");
    for (std::size_t s = 0; s < 16; ++s) {
        require(sc8[s] == sc64[s],
                "Wave 5.1 P1.01 invariant violated: pure local body work must satisfy localBody8 == localBody64");
    }
}

void testWave51PhysicalCostAndTemporalPredictor()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType wide128{core::ValueType::Logic, 128, false, core::LogicDomain::TwoState, {}};

    const auto mkIn = [&](std::string_view name, core::LogicalType ty) {
        const auto v = graph.createValue(graph.internSymbol(name), ty);
        graph.bindInputPort(name, v);
        return v;
    };
    const auto clk = mkIn("clock", bit);
    const auto altSig = mkIn("alt_sig", bit);
    const auto burstSig = mkIn("burst_sig", bit);
    const auto hotIn = mkIn("hot_in", byte);
    const auto coldIn = mkIn("cold_in", wide128);

    const auto posDet = graph.createTemporaryOperation(sim::op::edgeDetect);
    graph.addOperand(posDet, clk);
    graph.setAttr(posDet, "edge", std::string("posedge"));
    const auto posPulse = graph.createTemporaryValue(bit);
    graph.addResult(posDet, posPulse);

    // Hot op toggling on rising edges + silent heavy companion ops (for P0.20 companion-execution test).
    const auto hotXor = graph.createTemporaryOperation(grh::op::bitXor);
    graph.addOperand(hotXor, hotIn);
    graph.addOperand(hotXor, hotIn);
    const auto hotXorVal = graph.createTemporaryValue(byte);
    graph.addResult(hotXor, hotXorVal);
    graph.bindOutputPort("out_hot", hotXorVal);

    const auto hotAdd = graph.createTemporaryOperation(grh::op::add);
    graph.addOperand(hotAdd, hotIn);
    graph.addOperand(hotAdd, hotIn);
    const auto hotAddVal = graph.createTemporaryValue(byte);
    graph.addResult(hotAdd, hotAddVal);

    std::vector<core::OperationId> heavyCompanions;
    for (int i = 0; i < 6; ++i) {
        const auto mulOp = graph.createTemporaryOperation(grh::op::mul);
        graph.addOperand(mulOp, coldIn);
        graph.addOperand(mulOp, coldIn);
        const auto mv = graph.createTemporaryValue(wide128);
        graph.addResult(mulOp, mv);
        graph.bindOutputPort("out_mul_" + std::to_string(i), mv);
        heavyCompanions.push_back(mulOp);
    }

    const auto regA = graph.createOperation(grh::op::registerDecl, graph.internSymbol("core$reg_a"));
    graph.setAttr(regA, "width", std::int64_t{8});
    graph.setAttr(regA, "isSigned", false);
    const auto wrA = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.addOperand(wrA, posPulse);
    graph.addOperand(wrA, burstSig);
    graph.addOperand(wrA, hotAddVal);
    graph.setAttr(wrA, "regSymbol", std::string("core$reg_a"));

    const auto constZeroOp = graph.createTemporaryOperation(grh::op::constant);
    graph.setAttr(constZeroOp, "constValue", std::string("1'b0"));
    const auto constZero = graph.createTemporaryValue(bit);
    graph.addResult(constZeroOp, constZero);
    graph.bindOutputPort("out_zero", constZero);

    // Build a 64-phase trace:
    // - clock: k & 1 (32 rising at odd k=1,3..63; 31 falling at even k=2,4..62)
    // - alt_sig: alternates 0,1,0,1 on rising edges (k=1->0, k=3->1, k=5->0, ...)
    // - burst_sig: 8 rising edges = 1, 8 rising edges = 0, 8 = 1, 8 = 0 (trueProb=0.5, low transitions!)
    // - hot_in: changes ONLY on odd k (rising edges) when (k/2) % 2 == 0 (half of rising edges)
    // - cold_in: stays 0 everywhere (silent companion!)
    const EvolutionFixture fx(graph);
    const std::vector<EvolutionFixture::FieldSpec> fields{
        {"core$reg_a", 8, 1, 1, 0, 100, 100},
    };
    EvolutionFixture::BlockInput blk;
    blk.startEval = 100;
    blk.isVal = 0;
    blk.phases.resize(64);
    for (std::uint32_t k = 0; k < 64; ++k) {
        auto& p = blk.phases[k];
        p.evalIdx = 100 + k;
        p.pi[0] = k & 1u;
        const std::uint32_t riseIdx = k / 2;
        p.pi[1] = riseIdx & 1u;         // alt_sig: 0,1,0,1 across rising edges
        p.pi[2] = ((riseIdx / 8) & 1u) == 0 ? 1u : 0u; // burst_sig: 8 ones, 8 zeros, 8 ones, 8 zeros
        // Change hot_in only on even rising edges (k=1,5,9..61 -> active), hold on odd rising edges (k=3,7..63 -> idle).
        p.pi[3] = (k + 3u) / 4u;
        p.pi[4] = 0; // cold_in never changes!
    }
    const auto tr = fx.writeTrace("coremark.obs", fields, 4096, {blk});

    guide::BoolDiffOptions opts;
    opts.traces.push_back({tr, 1.0});
    opts.sketchPhases = 64;
    opts.targetTopology = guide::TargetTopology::forThreads(64, 8);
    opts.portableScenarios = 16;
    auto model = guide::GuideModelFixture::buildBoolDiff(graph, opts);

    // 1. P0.20 Execution-Region Companion Demand:
    // Fused EventDriven box with [hotAdd + 6 silent 128b mul companions]:
    // When hotAdd wakes, EventDriven MUST charge full companion body (strictly > GuardedGroup!).
    std::vector<core::OperationId> fusedMembers{hotAdd};
    fusedMembers.insert(fusedMembers.end(), heavyCompanions.begin(), heavyCompanions.end());
    std::uint64_t evSc[16]{}, gdSc[16]{}, dfSc[16]{};
    require(model.nodeScenarioWeights(50, fusedMembers, evSc, cost::ExecutionMode::EventDriven) == 16 &&
                model.nodeScenarioWeights(50, fusedMembers, gdSc, cost::ExecutionMode::GuardedGroup) == 16 &&
                model.nodeScenarioWeights(50, fusedMembers, dfSc, cost::ExecutionMode::DirectFastPure) == 16,
            "nodeScenarioWeights must support all three ExecutionModes");
    bool sawActiveGap = false;
    bool sawIdleGap = false;
    for (std::size_t s = 0; s < 16; ++s) {
        if (evSc[s] > 10) {
            // Active scenario: EventDriven charges all 6 heavy 128b muls, GuardedGroup charges only hotAdd!
            require(evSc[s] > gdSc[s] * 3,
                    "P0.20: active EventDriven region must charge full unguarded companion body (> 3x GuardedGroup)");
            sawActiveGap = true;
        } else {
            // Idle scenario: EventDriven/GuardedGroup sleep (~1), DirectFastPure still pays full body!
            require(evSc[s] == 1 && dfSc[s] > 40,
                    "P0.20: idle EventDriven box sleeps while DirectFastPure pays full body unconditionally");
            sawIdleGap = true;
        }
    }
    require(sawActiveGap && sawIdleGap, "Expected both active and idle scenarios in fused box test");

    // 2. P1.01/P1.02 Local Body Invariance & HwCostPriors Objective Separation:
    auto model8 = model;
    model8.setTargetTopology(guide::TargetTopology::forThreads(8, 8));
    std::uint64_t evSc8[16]{};
    require(model8.nodeScenarioWeights(50, fusedMembers, evSc8, cost::ExecutionMode::EventDriven) == 16,
            "8T nodeScenarioWeights failed");
    for (std::size_t s = 0; s < 16; ++s)
        require(evSc8[s] == evSc[s], "P1.01: localBody8 == localBody64 must hold for every scenario");
    require(approx(model8.hwPriors().wTotalWorkOverT, 0.35, 1e-6) &&
                approx(model.hwPriors().wTotalWorkOverT, 0.10, 1e-6) &&
                approx(model8.hwPriors().wMeanMakespan, 0.30, 1e-6) &&
                approx(model.hwPriors().wMeanMakespan, 0.55, 1e-6),
            "HwCostPriors must cleanly differentiate J_8 vs J_64 objective weights");

    // 3. P0.17/P0.18 Canonical Folded Need, Clone Invalidation & Epoch Tracking:
    const auto epoch0 = model.costEpoch().semanticEpoch;
    require(!model.portableScenariosStale(), "Fresh portable scenarios must not be stale");
    const auto cloneOp = graph.createTemporaryOperation(grh::op::add);
    graph.addOperand(cloneOp, hotIn);
    graph.addOperand(cloneOp, hotIn);
    const auto cloneVal = graph.createTemporaryValue(byte);
    graph.addResult(cloneOp, cloneVal);
    auto cloned = model;
    guide::inheritClonedRecords(cloned, hotAdd, cloneOp, hotAddVal, cloneVal);
    require(cloned.portableScenariosStale() && cloned.costEpoch().semanticEpoch > epoch0,
            "P0.18: inheritClonedRecords must mark portable scenarios stale and bump semanticEpoch");
    // Even while stale, live foldedNeed fallback charges the clone its FULL real execution cost (not halved!).
    std::uint64_t origOnly[16]{}, cloneOnly[16]{};
    const core::OperationId origArr[]{hotAdd};
    const core::OperationId cloneArr[]{cloneOp};
    require(cloned.nodeScenarioWeights(4, origArr, origOnly) == 16 &&
                cloned.nodeScenarioWeights(4, cloneArr, cloneOnly) == 16,
            "Stale fallback must still evaluate original and clone cleanly");
    for (std::size_t s = 0; s < 16; ++s)
        require(origOnly[s] == cloneOnly[s], "P0.18: physical clone must incur full real body cost");
    cloned.refreshPortableScenarios();
    require(!cloned.portableScenariosStale(), "refreshPortableScenarios must clear staleness");

    // Verify P0.17: foldEventNeeds() overrides boolDiffOpFolded in foldedNeed() and marks portable scenarios stale!
    partition::Schedule sched;
    sched.cones = partition::classifyCones(graph, 1, false, {}, true);
    const auto events = partition::analyzeEvents(graph, sched.cones);
    std::vector<core::OperationId> computeUnits;
    for (const auto op : graph.operations()) {
        if (sched.cones.operations.contains(op) && sched.cones.operations.at(op) == partition::Cone::Compute)
            computeUnits.push_back(op);
    }
    // Fold hotAdd into emptyEvent -> foldedNeed(hotAdd) becomes all-zero!
    std::vector<std::uint32_t> emptyDomains(computeUnits.size(), partition::topEvent);
    for (std::size_t i = 0; i < computeUnits.size(); ++i) {
        if (computeUnits[i] == hotAdd)
            emptyDomains[i] = partition::emptyEvent;
    }
    auto foldedModel = cloned;
    guide::foldEventNeeds(foldedModel, graph, events, computeUnits, {events.domains(), emptyDomains});
    require(foldedModel.portableScenariosStale(), "P0.17: foldEventNeeds must mark pre-fold portable scenarios stale");
    require(guide::count(foldedModel.foldedNeed(hotAdd)) == 0,
            "P0.17: foldedNeed() must return canonical schedule-specific eventNeeds_");
    std::uint64_t foldedSc[16]{};
    require(foldedModel.nodeScenarioWeights(4, origArr, foldedSc) == 16, "Folded scenario query failed");
    for (std::size_t s = 0; s < 16; ++s)
        require(foldedSc[s] == 1, "P0.17: op folded into emptyEvent must have idle weight 1 in all scenarios");
    foldedModel.refreshPortableScenarios();
    require(!foldedModel.portableScenariosStale(), "refreshPortableScenarios after foldEventNeeds failed");
    guide::invalidateEventNeeds(foldedModel);
    require(foldedModel.portableScenariosStale(), "P0.18: invalidateEventNeeds must mark fold-built scenarios stale");

    // 4. §5.8 Bit-Parallel Chronological 2-Bit Saturating Branch Predictor Verification:
    const auto risingMask = model.risingPhaseMask();
    const auto constBr = model.evaluateBranch(constZero, risingMask);
    require(constBr.valid && constBr.mispredictRate2Bit == 0.0 && constBr.transitionProb == 0.0,
            "Constant signal must have exact 0.0 mispredicts and 0.0 transitions");

    const auto altBr = model.evaluateBranch(altSig, risingMask);
    // Rising indices 0..31 -> alt_sig is 0,1,0,1,... starting from state=1 (weakly not-taken):
    // t=0: y=0, pred=0 (hit!), s=0; t=1: y=1, pred=0 (miss), s=1; t=2: y=0, pred=0 (hit), s=0; ...
    // Let's compare directly against an independent scalar 2-bit saturating reference!
    auto scalarRef2Bit = [](const std::vector<int>& seq) {
        int s = 1, miss = 0, trans = 0;
        for (std::size_t i = 0; i < seq.size(); ++i) {
            if (i > 0 && seq[i] != seq[i - 1])
                ++trans;
            const int pred = (s >= 2) ? 1 : 0;
            if (pred != seq[i])
                ++miss;
            s = seq[i] ? std::min(3, s + 1) : std::max(0, s - 1);
        }
        return std::pair{static_cast<double>(miss) / static_cast<double>(seq.size()),
                         static_cast<double>(trans) / static_cast<double>(seq.size() - 1)};
    };
    std::vector<int> altSeq(32), burstSeq(32);
    for (int i = 0; i < 32; ++i) {
        altSeq[i] = i & 1;
        burstSeq[i] = ((i / 8) & 1) == 0 ? 1 : 0;
    }
    const auto [altMissRef, altTransRef] = scalarRef2Bit(altSeq);
    const auto [burstMissRef, burstTransRef] = scalarRef2Bit(burstSeq);
    const auto burstBr = model.evaluateBranch(burstSig, risingMask);
    require(altBr.valid && altBr.executedSamples == 32 &&
                approx(altBr.trueProb, 0.5, 1e-6) &&
                approx(altBr.transitionProb, altTransRef, 1e-6) &&
                approx(altBr.mispredictRate2Bit, altMissRef, 1e-6),
            "Bit-parallel 2-bit predictor must match scalar reference bit-for-bit on alternating sequence");
    require(burstBr.valid && burstBr.executedSamples == 32 &&
                approx(burstBr.trueProb, 0.5, 1e-6) &&
                approx(burstBr.transitionProb, burstTransRef, 1e-6) &&
                approx(burstBr.mispredictRate2Bit, burstMissRef, 1e-6) &&
                burstBr.mispredictRate2Bit < 0.25,
            "Bit-parallel 2-bit predictor must match scalar reference and beat 0.50 IID on bursty signal");

    // 5. L2 Physical Edge Latency, Writer Bounce, Activation Novelty & Zen-4 Idiom Costs:
    require(model.evaluatePhysicalEdgeLatency(cost::DistanceClass::SameCore, 4, true) == 0.0,
            "SameCore edge latency must be strictly 0");
    const double intra0 = model.evaluatePhysicalEdgeLatency(cost::DistanceClass::IntraCcd, 0, true);
    const double intra1 = model.evaluatePhysicalEdgeLatency(cost::DistanceClass::IntraCcd, 1, true);
    const double cross1 = model.evaluatePhysicalEdgeLatency(cost::DistanceClass::CrossCcd, 1, true);
    const double cross20 = model.evaluatePhysicalEdgeLatency(cost::DistanceClass::CrossCcd, 20, true);
    require(intra0 > 0.0 && intra1 > intra0 && cross1 > intra1 && cross20 > cross1,
            "Piecewise physical edge latency must be strictly monotone in distance and cache lines");
    require(approx(model.evaluateSameLineRemoteNotify(1), 816.0, 1e-6) &&
                approx(model.evaluateSameLineRemoteNotify(2), 864.0, 1e-6) &&
                approx(model.evaluateCoherenceReacquireProb(0.5, 0.5), 1.0 / 3.0, 1e-6) &&
                approx(model.evaluateWriterBounceDelta(4, 1, 8), 0.5, 1e-6),
            "Physical same-line notify, coherence reacquire, and O(1) writer bounce formulas must match contract");

    guide::PhysicalActivationSite siteLowNov;
    siteLowNov.distinctLines = 2;
    siteLowNov.crossCcdWords = 4;
    siteLowNov.remoteCcdCount = 2;
    siteLowNov.concurrentWritersOnLine = 4;
    siteLowNov.existingBitProb = 0.90;
    auto siteHighNov = siteLowNov;
    siteHighNov.existingBitProb = 0.10;
    const auto aLow = model.estimatePhysicalActivationCost(0.5, siteLowNov);
    const auto aHigh = model.estimatePhysicalActivationCost(0.5, siteHighNov);
    require(aHigh.expectedAtomicRmw > aLow.expectedAtomicRmw * 5.0 && aHigh.expectedTicks > aLow.expectedTicks * 3.0,
            "P1.04: higher existingBitProb (read-before-RMW hit) must sharply reduce atomic RMW & tick cost");

    const auto popC = guide::estimateZen4IdiomCost(guide::Zen4IdiomKind::Popcount, 64, 1);
    const auto packC = guide::estimateZen4IdiomCost(guide::Zen4IdiomKind::Bitpack, 64, 32);
    const auto blsiC = guide::estimateZen4IdiomCost(guide::Zen4IdiomKind::Blsi, 64, 1);
    require(blsiC.bodyTicks < popC.bodyTicks && packC.bodyTicks > popC.bodyTicks * 8.0,
            "Zen-4 idiom cost model must price scattered bitpack far above blsi/popcnt");

    // 6. P0.24 Explicit #topology TSV Compatibility Enforcement:
    const auto tsv64 = tr.parent_path() / "topo64.tsv";
    {
        std::ofstream out(tsv64);
        out << "#topology threads=64 ccds=8\n";
        out << "#scenarios 2 coremark microbench\n";
        out << "#weights 0.75 0.25\n";
        out << "S\tcore$reg_a\t100,200\n";
    }
    const auto tsv8 = tr.parent_path() / "topo8.tsv";
    {
        std::ofstream out(tsv8);
        out << "#topology threads=8 ccds=1\n";
        out << "#scenarios 2 coremark microbench\n";
        out << "#weights 0.6 0.4\n";
        out << "S\tcore$reg_a\t50,60\n";
    }
    // Mismatched 64T TSV on 8T model MUST throw when called directly without allowCrossTopology!
    bool threwMismatch = false;
    try {
        auto tmp8 = model8;
        guide::GuideModelFixture::loadScenarios(tmp8, graph, tsv64, 0.85, false);
    } catch (const std::exception&) {
        threwMismatch = true;
    }
    require(threwMismatch, "P0.24: loading #topology threads=64 TSV onto 8T model must fail without override");
    // Matching 8T TSV on 8T model MUST succeed and preserve explicit #weights!
    auto tmp8Ok = model8;
    const auto st8 = guide::GuideModelFixture::loadScenarios(tmp8Ok, graph, tsv8, 0.85, false);
    require(st8.scenarioCount == 2 && tmp8Ok.scenarioWorkloadWeights().size() == 2 &&
                approx(tmp8Ok.scenarioWorkloadWeights()[0], 0.6, 1e-6) &&
                approx(tmp8Ok.scenarioWorkloadWeights()[1], 0.4, 1e-6),
            "P0.24: matching #topology threads=8 TSV must load cleanly with normalized #weights");
}

void testV050WordOpsBoolDiffAndSizes()
{
    // Verify upstream v0.5.0 static emission size entries are strictly preserved:
    require(guide::estimateEmissionSize(sim::op::ctz, 8) == 4 &&
                guide::estimateEmissionSize(sim::op::clz, 8) == 4 &&
                guide::estimateEmissionSize(sim::op::popcount, 8) == 2 &&
                guide::estimateEmissionSize(sim::op::bitpack, 8) == 15 &&
                guide::estimateEmissionSize(sim::op::oneHotMux, 8) == 33,
            "Upstream v0.5.0 word-op estimateEmissionSize entries must be preserved");

    // Verify exact 64-phase bit-parallel BoolDiff evaluation on all 5 v0.5.0 word ops!
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType w2{core::ValueType::Logic, 2, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType w3{core::ValueType::Logic, 3, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType w4{core::ValueType::Logic, 4, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};

    const auto mkIn = [&](std::string_view name, core::LogicalType ty) {
        const auto v = graph.createValue(graph.internSymbol(name), ty);
        graph.bindInputPort(name, v);
        return v;
    };
    const auto clk = mkIn("clock", bit);
    const auto lo2 = mkIn("lo2", w2);
    const auto hi2 = mkIn("hi2", w2);
    const auto sel2 = mkIn("sel2", w2);
    (void)clk;

    // 1. bitpack(lo2, hi2) -> 4-bit word (low field first!).
    const auto bpOp = graph.createTemporaryOperation(sim::op::bitpack);
    graph.addOperand(bpOp, lo2);
    graph.addOperand(bpOp, hi2);
    const auto bpVal = graph.createTemporaryValue(w4);
    graph.addResult(bpOp, bpVal);
    graph.bindOutputPort("out_bp", bpVal);

    // 2. ctz(bpVal, 3'd4) & clz(bpVal, 3'd4) & popcount(bpVal).
    const auto emptyOp = graph.createTemporaryOperation(grh::op::constant);
    graph.setAttr(emptyOp, "constValue", std::string("3'd4"));
    const auto emptyVal = graph.createTemporaryValue(w3);
    graph.addResult(emptyOp, emptyVal);

    const auto ctzOp = graph.createTemporaryOperation(sim::op::ctz);
    graph.addOperand(ctzOp, bpVal);
    graph.addOperand(ctzOp, emptyVal);
    const auto ctzVal = graph.createTemporaryValue(w3);
    graph.addResult(ctzOp, ctzVal);
    graph.bindOutputPort("out_ctz", ctzVal);

    const auto clzOp = graph.createTemporaryOperation(sim::op::clz);
    graph.addOperand(clzOp, bpVal);
    graph.addOperand(clzOp, emptyVal);
    const auto clzVal = graph.createTemporaryValue(w3);
    graph.addResult(clzOp, clzVal);
    graph.bindOutputPort("out_clz", clzVal);

    const auto popOp = graph.createTemporaryOperation(sim::op::popcount);
    graph.addOperand(popOp, bpVal);
    const auto popVal = graph.createTemporaryValue(w3);
    graph.addResult(popOp, popVal);
    graph.bindOutputPort("out_pop", popVal);

    // 3. oneHotMux(sel2, 8'h5A, 8'hA5) with atMostOneHot=true.
    const auto c0Op = graph.createTemporaryOperation(grh::op::constant);
    graph.setAttr(c0Op, "constValue", std::string("8'h5a"));
    const auto c0Val = graph.createTemporaryValue(byte);
    graph.addResult(c0Op, c0Val);
    const auto c1Op = graph.createTemporaryOperation(grh::op::constant);
    graph.setAttr(c1Op, "constValue", std::string("8'ha5"));
    const auto c1Val = graph.createTemporaryValue(byte);
    graph.addResult(c1Op, c1Val);

    const auto ohmOp = graph.createTemporaryOperation(sim::op::oneHotMux);
    graph.addOperand(ohmOp, sel2);
    graph.addOperand(ohmOp, c0Val);
    graph.addOperand(ohmOp, c1Val);
    graph.setAttr(ohmOp, "atMostOneHot", true);
    const auto ohmVal = graph.createTemporaryValue(byte);
    graph.addResult(ohmOp, ohmVal);
    graph.bindOutputPort("out_ohm", ohmVal);

    // Trace:
    // - k even: lo2=0, hi2=0 -> bp=0000 -> ctz=4, clz=4, pop=0; sel2=01 -> ohm=0x5A (nonzero!)
    // - k odd:  lo2=2, hi2=1 -> bp=0110 -> ctz=1, clz=1, pop=2; sel2=00 -> ohm=0x00 (zero!)
    // Every single word op toggles on ALL 63 transitions, and pop/ohm truth is exact 32/64!
    const EvolutionFixture fx(graph);
    EvolutionFixture::BlockInput blk;
    blk.startEval = 0;
    blk.isVal = 0;
    blk.phases.resize(64);
    for (std::uint32_t k = 0; k < 64; ++k) {
        auto& p = blk.phases[k];
        p.evalIdx = k;
        p.pi[0] = k & 1u;
        p.pi[1] = (k & 1u) ? 2u : 0u;
        p.pi[2] = (k & 1u) ? 1u : 0u;
        p.pi[3] = (k & 1u) ? 0u : 1u;
    }
    const auto tr = fx.writeTrace("wordops.obs", {}, 4096, {blk});
    guide::BoolDiffOptions opts;
    opts.traces.push_back({tr, 1.0});
    opts.sketchPhases = 64;
    opts.guideUse = guide::GuideUse::PlacementOnly;
    const auto model = guide::GuideModelFixture::buildBoolDiff(graph, opts);

    require(approx(model.toggleProb(bpVal), 1.0, 1e-6) &&
                approx(model.toggleProb(ctzVal), 1.0, 1e-6) &&
                approx(model.toggleProb(clzVal), 1.0, 1e-6) &&
                approx(model.toggleProb(popVal), 1.0, 1e-6) &&
                approx(model.toggleProb(ohmVal), 1.0, 1e-6),
            "All 5 v0.5.0 word ops must propagate exact bit-sliced toggles in BoolDiff");
    require(approx(model.trueProb(popVal), 0.5, 1e-6) &&
                approx(model.trueProb(ohmVal), 0.5, 1e-6) &&
                approx(model.trueProb(ctzVal), 1.0, 1e-6) &&
                approx(model.trueProb(clzVal), 1.0, 1e-6),
            "All 5 v0.5.0 word ops must produce exact truth probabilities in BoolDiff");
    require(model.placementOnly() && model.forStructuralPacking().sampleCount() == 0,
            "PlacementOnly model must return empty model from forStructuralPacking() to preserve v0.5.0 Stage-2");
    require(model.zen4OpBodyTicks(ohmOp) > model.zen4OpBodyTicks(popOp),
            "Zen-4 op cost must price oneHotMux above scalar popcount");
}

void testHotClassificationExactMinCut()
{
    // Exhaustive brute-force verification of our 3-label s-t min-cut reduction
    // (EventDriven / GuardedGroup / DirectFastPure + shared features + guarded groups +
    //  joint Push/PullGeneration delivery + structural implications) over 25 randomized
    // instances (each enumerating all 3^5 * 2^2 = 972 assignments -> 24,300 total checks!).
    std::uint64_t rng = 0x9e3779b97f4a7c15ULL;
    const auto nextRand = [&]() -> double {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return static_cast<double>((rng * 0x2545F4914F6CDD1DULL) >> 11) * (1.0 / 9007199254740992.0);
    };

    for (int trial = 0; trial < 25; ++trial) {
        guide::HotClassificationProblem prob;
        const std::uint32_t N = 5;
        prob.nodes.resize(N);
        for (std::uint32_t v = 0; v < N; ++v) {
            auto& nd = prob.nodes[v];
            nd.id = v;
            nd.costEventDriven = 5.0 + 30.0 * nextRand();
            nd.costGuardedGroup = 5.0 + 30.0 * nextRand();
            nd.costDirectFast = 5.0 + 30.0 * nextRand();
            nd.allowGuarded = (trial % 5 != 0) || (v != 2);
            nd.allowDirect = (trial % 7 != 0) || (v != 4);
            nd.forceDirect = (trial % 11 == 0) && (v == 0);
        }
        // Two shared removable features
        prob.sharedFeatures.push_back({4.0 + 15.0 * nextRand(), {0, 1, 2}, true});
        prob.sharedFeatures.push_back({2.0 + 10.0 * nextRand(), {2, 3}, false});
        // One shared guarded-group setup cost
        prob.guardedGroups.push_back({3.0 + 12.0 * nextRand(), {1, 3, 4}});
        // Two submodular Push/Pull delivery groups (one normal slope, one reversed slope!)
        {
            guide::HotDeliveryGroup dg0;
            dg0.id = 0;
            dg0.pushFixedTicks = 1.0 + 8.0 * nextRand();
            dg0.pullFixedTicks = 4.0 + 12.0 * nextRand();
            dg0.consumers = {0, 1, 3};
            for (int k = 0; k < 3; ++k) {
                const double q = 1.0 + 4.0 * nextRand();
                const double p = q + 6.0 * nextRand(); // p >= q
                dg0.pullPerColdTicks.push_back(q);
                dg0.pushPerColdTicks.push_back(p);
            }
            prob.deliveryGroups.push_back(std::move(dg0));
        }
        {
            guide::HotDeliveryGroup dg1;
            dg1.id = 1;
            dg1.pushFixedTicks = 3.0 + 10.0 * nextRand();
            dg1.pullFixedTicks = 1.0 + 6.0 * nextRand();
            dg1.consumers = {1, 2, 4};
            for (int k = 0; k < 3; ++k) {
                const double p = 1.0 + 4.0 * nextRand();
                const double q = p + 5.0 * nextRand(); // q >= p (reversed polarity!)
                dg1.pushPerColdTicks.push_back(p);
                dg1.pullPerColdTicks.push_back(q);
            }
            prob.deliveryGroups.push_back(std::move(dg1));
        }
        if (trial % 3 == 0)
            prob.implications.push_back({3, 1}); // z_3 <= z_1

        const auto sol = guide::solveHotClassification(prob, 0.0);
        require(sol.nonSubmodularGroupsFixed == 0, "Submodular test instance must not trigger non-submodular fallback");

        // Exact brute-force enumeration over all 3^5 * 2^2 = 972 assignments!
        double bestBrute = std::numeric_limits<double>::infinity();
        for (int mask = 0; mask < 243; ++mask) {
            std::array<int, 5> x{};
            int tmp = mask;
            bool ok = true;
            for (int v = 0; v < 5; ++v) {
                x[v] = tmp % 3;
                tmp /= 3;
                const auto& nd = prob.nodes[v];
                if (nd.forceDirect && x[v] != 2) ok = false;
                if (!nd.allowDirect && x[v] == 2) ok = false;
                if (!nd.allowGuarded && x[v] == 1) ok = false;
            }
            for (const auto& imp : prob.implications)
                if (x[imp.dependent] == 2 && x[imp.prerequisite] != 2) ok = false;
            if (!ok)
                continue;

            double baseE = 0.0;
            for (int v = 0; v < 5; ++v) {
                baseE += (x[v] == 0) ? prob.nodes[v].costEventDriven
                       : (x[v] == 1) ? prob.nodes[v].costGuardedGroup
                                     : prob.nodes[v].costDirectFast;
            }
            for (const auto& sf : prob.sharedFeatures) {
                bool allP = true;
                for (auto v : sf.requiredConsumers)
                    if (sf.requireDirect ? (x[v] != 2) : (x[v] == 0)) allP = false;
                if (!allP) baseE += sf.savingTicks;
            }
            for (const auto& gg : prob.guardedGroups) {
                bool anyU = false;
                for (auto v : gg.members)
                    if (x[v] > 0) anyU = true;
                if (anyU) baseE += gg.setupCostTicks;
            }
            for (int dm = 0; dm < 4; ++dm) {
                double e = baseE;
                for (int d = 0; d < 2; ++d) {
                    const bool isPush = ((dm >> d) & 1) != 0;
                    const auto& dg = prob.deliveryGroups[d];
                    e += isPush ? dg.pushFixedTicks : dg.pullFixedTicks;
                    for (std::size_t i = 0; i < dg.consumers.size(); ++i) {
                        if (x[dg.consumers[i]] != 2)
                            e += isPush ? dg.pushPerColdTicks[i] : dg.pullPerColdTicks[i];
                    }
                }
                if (e < bestBrute)
                    bestBrute = e;
            }
        }
        require(std::abs(sol.totalEnergyTicks - bestBrute) < 1e-2,
                "3-label s-t min-cut must match exact global brute-force optimum on all 24,300 assignments");
    }

    // Verify outer Lagrangian code-size budget bisection enforces maxExtraCodeBytes cleanly!
    guide::HotClassificationProblem bprob;
    for (std::uint32_t v = 0; v < 6; ++v) {
        guide::HotCandidateNode nd;
        nd.id = v;
        nd.costEventDriven = 100.0;
        nd.costGuardedGroup = 85.0;
        nd.costDirectFast = 75.0 - 10.0 * static_cast<double>(v); // higher v saves more!
        nd.codeBytesGuarded = 50.0;
        nd.codeBytesDirect = 100.0;
        bprob.nodes.push_back(nd);
    }
    const auto unb = guide::solveHotClassification(bprob, 0.0);
    require(unb.directCount == 6 && approx(unb.extraCodeBytes, 600.0, 1e-6),
            "Unbudgeted cut should promote all 6 profitable nodes");
    const auto bud = guide::solveHotClassificationWithBudget(bprob, 250.0);
    require(bud.extraCodeBytes <= 250.0 + 1e-6 && bud.savedTicks > 0.0 && bud.directCount <= 2,
            "Lagrangian code-size budget must enforce extraCodeBytes <= 250 while keeping top profitable nodes");
}

void testPhase3HotClassificationBuilderAndAbi()
{
    // Verify Phase-3 Module A Joint Spec #1 builder:
    // 1. Pre-Dinic strict G4 zero-waste GuardedGroup contraction (contiguous same task/byte/notifySig)
    // 2. Indivisible shared-helper equality lock (H11)
    // 3. All-Direct physical byte & producer plainStore() shared features (incl. codeByteSaving)
    // 4. Tiered Push vs PullLine partial-pull submodularity (nonSubmodularGroupsFixed == 0) + 8T pull disabled
    // 5. HotClassificationMapping::expandNodeModes() round-trip
    core::Design design;
    auto& graph = design.createGraph("p3_hot");
    design.markAsTop("p3_hot");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};

    const auto inA = graph.createTemporaryValue(byte);
    const auto inB = graph.createTemporaryValue(byte);
    graph.bindInputPort("a", inA);
    graph.bindInputPort("b", inB);

    std::vector<core::OperationId> ops;
    for (int i = 0; i < 8; ++i) {
        const auto op = graph.createTemporaryOperation(grh::op::bitXor);
        graph.addOperand(op, inA);
        graph.addOperand(op, inB);
        graph.addResult(op, graph.createTemporaryValue(byte));
        ops.push_back(op);
    }

    guide::Model emptyModel;
    std::vector<std::array<core::OperationId, 1>> memberStore(8);
    for (std::size_t i = 0; i < 8; ++i)
        memberStore[i][0] = ops[i];

    // Layout:
    //   Nodes 0,1,2: same task=0, byte=0, slots 0..2, identical notifySig=7 -> contracts into G4 unit!
    //   Node 3:      same task=0, byte=0, slot 3, different notifySig=8 -> singleton
    //   Nodes 4,5:   task=1, byte=1, slots 8..9, helperRunId=42 (node 5 NOT allowDirect -> locks node 4 off!)
    //   Nodes 6,7:   task=2, byte=2, slots 16..17, pure D0, remote CCD consumers of edge 0
    std::vector<guide::ModelHotNodeDesc> nodes(8);
    for (std::size_t i = 0; i < 8; ++i) {
        nodes[i].staticCost = (i < 3) ? 40 : 2;
        nodes[i].members = memberStore[i];
        nodes[i].semanticFlags = guide::kHotPureD1D5 | guide::kHotDominantOnlyGate;
    }
    nodes[0].taskId = 0; nodes[0].taskByteId = 0; nodes[0].slotIndex = 0; nodes[0].notifySignatureId = 7;
    nodes[1].taskId = 0; nodes[1].taskByteId = 0; nodes[1].slotIndex = 1; nodes[1].notifySignatureId = 7;
    nodes[2].taskId = 0; nodes[2].taskByteId = 0; nodes[2].slotIndex = 2; nodes[2].notifySignatureId = 7;
    nodes[3].taskId = 0; nodes[3].taskByteId = 0; nodes[3].slotIndex = 3; nodes[3].notifySignatureId = 8;

    nodes[4].taskId = 1; nodes[4].taskByteId = 1; nodes[4].slotIndex = 8; nodes[4].helperRunId = 42;
    nodes[5].taskId = 1; nodes[5].taskByteId = 1; nodes[5].slotIndex = 9; nodes[5].helperRunId = 42;
    nodes[5].semanticFlags = guide::kHotPureD1D5; // missing kHotDominantOnlyGate -> !allowDirect!

    nodes[6].taskId = 2; nodes[6].taskByteId = 2; nodes[6].slotIndex = 16;
    nodes[7].taskId = 3; nodes[7].taskByteId = 3; nodes[7].slotIndex = 24;
    nodes[6].staticCost = 80; // heavy cold consumer so stays non-Direct -> tests PullLine!
    nodes[7].staticCost = 80;
    nodes[6].semanticFlags = guide::kHotPureD1D5; // non-Direct consumer
    nodes[7].semanticFlags = guide::kHotPureD1D5;

    // Mixed-domain edge: consumer 3 is SameTask (fixed-Push), consumers 6,7 are CrossCcdAtomic + fastReachable (Pull!).
    guide::ModelHotEdgeDesc e0;
    e0.producerNode = 0;
    e0.producerTaskId = 0;
    e0.producerCcdId = 0;
    e0.consumerNodes = {3, 6, 7};
    e0.consumerTaskIds = {0, 2, 3};
    e0.consumerCcdIds = {0, 1, 2};
    e0.consumerPushTiers = {
        guide::HotPushTier::SameTask,
        guide::HotPushTier::CrossCcdAtomic,
        guide::HotPushTier::CrossCcdAtomic,
    };
    e0.consumerFastReachable = {0, 1, 1};
    e0.allowPull = true;
    e0.plainStoreEligible = false;

    // Multi-CCD (64T, 8 CCDs) build & solve:
    guide::HotPlanBuildOptions opts64;
    opts64.workerThreads = 64;
    opts64.cacheGroups = 8;
    opts64.topologyFingerprint = 0x12345678ULL;
    const auto built64 = guide::buildHotClassificationProblem(emptyModel, nodes, std::span(&e0, 1), opts64);

    // Nodes 0,1,2 must contract into a single G4 unit -> 6 total units instead of 8!
    require(built64.problem.nodes.size() == 6,
            "Strict G4 contraction must merge contiguous nodes 0,1,2 into 1 unit (6 total units)");
    require(built64.mapping.nodeToUnit[0] == built64.mapping.nodeToUnit[1] &&
                built64.mapping.nodeToUnit[1] == built64.mapping.nodeToUnit[2],
            "G4 members 0,1,2 must map to the same contracted unit");
    const auto g4Unit = built64.mapping.nodeToUnit[0];
    require(built64.problem.nodes[g4Unit].allowGuarded &&
                built64.problem.nodes[g4Unit].codeBytesGuarded < 0.0,
            "Contracted G4 unit must allow GuardedGroup with negative .text delta");

    // Indivisible helper lock: node 5 is !allowDirect, so node 4 must also be locked !allowDirect!
    require(!built64.problem.nodes[built64.mapping.nodeToUnit[4]].allowDirect &&
                !built64.problem.nodes[built64.mapping.nodeToUnit[5]].allowDirect,
            "Indivisible helper run H11 must lock all helper members together");

    // Partial-pull check: only consumers {6, 7} enter PullLine delivery group, consumer 3 stays fixed-Push!
    require(built64.mapping.edgeToDeliveryGroup[0] != guide::kNoHotId,
            "Multi-CCD CrossCcdAtomic edge must emit a PullLine delivery group");
    require(built64.mapping.edgePullRanges[0].count == 2,
            "Only the 2 fastReachable CrossCcdAtomic consumers (6,7) should be in edgePullRanges");

    const auto sol64 = guide::solveHotClassificationWithBudget(built64.problem, 0.0);
    require(sol64.nonSubmodularGroupsFixed == 0,
            "Phase-3 tiered delivery builder must guarantee nonSubmodularGroupsFixed == 0");
    require(sol64.pullCount == 1,
            "High-cost CrossCcdAtomic edge with cold consumers should select PullGeneration on 64T");
    const auto expanded = built64.mapping.expandNodeModes(sol64);
    require(expanded.size() == 8 && expanded[0] == expanded[1] && expanded[1] == expanded[2],
            "expandNodeModes must map all G4 members consistently");

    // Single-CCD (8T, cacheGroups=1) must disable PullGeneration completely!
    guide::HotPlanBuildOptions opts8 = opts64;
    opts8.workerThreads = 8;
    opts8.cacheGroups = 1;
    const auto built8 = guide::buildHotClassificationProblem(emptyModel, nodes, std::span(&e0, 1), opts8);
    require(built8.mapping.edgeToDeliveryGroup[0] == guide::kNoHotId && built8.problem.deliveryGroups.empty(),
            "Single-CCD (8T, cacheGroups=1) must disable PullGeneration");
}

void testPhase4JointFeedbackAndRepCutClosure()
{
    // 1. Verify exact 2-level fanin CCD-RepCut min-cut closure (Astra §1.6 counterexample):
    //    remote_state (v2, fixed remote) -> a (v3, copy=3) -> b (v4, copy=3) -> local_sink (v5, fixed local)
    //    import costs: (v2->a)=1, (a->b)=12, (b->v5)=10.
    //    Greedy fails on b alone (3+12=15 > 10); exact Dinic replicates {a, b} for total cost 3+3+1 = 7 < 10!
    constexpr std::uint64_t INF = 1'000'000ULL;
    const std::array<guide::CcdRepCutArc, 7> arcs{{
        {0, 5, INF},  // s -> local_sink (fixed local)
        {2, 1, INF},  // remote_state -> t (fixed remote)
        {3, 1, 3},    // optional replica a -> t (copy cost 3)
        {4, 1, 3},    // optional replica b -> t (copy cost 3)
        {5, 4, 10},   // reversed dep b -> local_sink (import cost 10)
        {4, 3, 12},   // reversed dep a -> b (import cost 12)
        {3, 2, 1},    // reversed dep remote_state -> a (import cost 1)
    }};
    guide::CcdRepCutProblem rcProb{6, static_cast<std::uint32_t>(arcs.size()), 0, 1, arcs.data()};
    std::array<std::uint8_t, 6> reach{};
    guide::CcdRepCutSolution rcSol{0, reach.data()};
    require(guide::solveCcdRepCutClosure(rcProb, rcSol), "solveCcdRepCutClosure must succeed");
    require(rcSol.cutCost == 7 && reach[3] == 1 && reach[4] == 1 && reach[2] == 0 && reach[5] == 1,
            "Exact CCD-RepCut closure must replicate 2-level fanin {a,b} for cutCost=7 (beating greedy=10)");

    // 2. Verify Phase-4 sparse-safe DirectFastPure + cross-CCD plainStore RFO guard + HotModeFeedback split nets!
    core::Design design;
    auto& graph = design.createGraph("p4_joint");
    design.markAsTop("p4_joint");
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};
    const auto inA = graph.createTemporaryValue(byte);
    const auto inB = graph.createTemporaryValue(byte);
    graph.bindInputPort("a", inA);
    graph.bindInputPort("b", inB);

    std::vector<core::OperationId> ops(4);
    std::vector<std::array<core::OperationId, 1>> members(4);
    for (int i = 0; i < 4; ++i) {
        ops[i] = graph.createTemporaryOperation(grh::op::bitXor);
        graph.addOperand(ops[i], inA);
        graph.addOperand(ops[i], inB);
        graph.addResult(ops[i], graph.createTemporaryValue(byte));
        members[i][0] = ops[i];
    }

    guide::Model emptyModel;
    std::vector<guide::ModelHotNodeDesc> nodes(4);
    for (int i = 0; i < 4; ++i) {
        nodes[i].staticCost = (i < 2) ? 2 : 60;
        nodes[i].members = members[i];
        nodes[i].taskId = static_cast<guide::HotId>(i);
        nodes[i].taskByteId = static_cast<guide::HotId>(i);
        nodes[i].slotIndex = static_cast<guide::HotId>(i * 8);
        nodes[i].semanticFlags = (i < 2)
            ? (guide::kHotPureD1D5 | guide::kHotDominantOnlyGate)
            : guide::kHotPureD1D5; // nodes 2,3 stay EventDriven
    }

    // e0: 0 -> 1 (same CCD, all Direct -> plainStore! PushActivation net deleted!)
    // e1: 0 -> {2, 3} (cross-CCD CrossCcdAtomic -> PullLine! One physical PullLine net!)
    guide::ModelHotEdgeDesc e0;
    e0.producerNode = 0; e0.producerTaskId = 0; e0.producerCcdId = 0;
    e0.consumerNodes = {1}; e0.consumerTaskIds = {1}; e0.consumerCcdIds = {0};
    e0.consumerPushTiers = {guide::HotPushTier::IntraCcdOrdered};
    e0.consumerFastReachable = {1};
    e0.plainStoreEligible = true;

    guide::ModelHotEdgeDesc e1;
    e1.producerNode = 0; e1.producerTaskId = 0; e1.producerCcdId = 0;
    e1.consumerNodes = {2, 3}; e1.consumerTaskIds = {2, 3}; e1.consumerCcdIds = {1, 2};
    e1.consumerPushTiers = {guide::HotPushTier::CrossCcdAtomic, guide::HotPushTier::CrossCcdAtomic};
    e1.consumerFastReachable = {1, 1};
    e1.allowPull = true;
    e1.plainStoreEligible = false;

    const std::array<guide::ModelHotEdgeDesc, 2> edges{e0, e1};
    guide::HotPlanBuildOptions opts;
    opts.workerThreads = 64;
    opts.cacheGroups = 8;
    opts.minDirectActProb = 0.0; // emptyModel has no traces; test structural feedback directly

    const auto seed = guide::buildSeedHotFeedback(emptyModel, nodes, edges, opts);
    require(seed.iteration == 0 && seed.nodes.size() == 4 && seed.boundaries.size() == 2,
            "buildSeedHotFeedback must populate Pass-0 seed feedback");

    const auto built = guide::buildHotClassificationProblem(emptyModel, nodes, edges, opts);
    const auto sol = guide::solveHotClassificationWithBudget(built.problem, 0.0);
    require(sol.nonSubmodularGroupsFixed == 0 && sol.pullCount == 1,
            "Phase-4 Dinic must preserve nonSubmodularGroupsFixed == 0 and select PullLine on e1");

    const auto fb1 = guide::buildModeFeedback(emptyModel, nodes, edges, built.mapping, sol, opts, &seed);
    require(fb1.iteration == 1 && fb1.boundaries[0].plainStore == 1,
            "All-Direct boundary e0 must mark plainStore=1 and drop PushActivation net");
    require(fb1.boundaries[1].deliveryKind == cost::DeliveryKind::PullGeneration &&
                fb1.boundaries[1].physicalPullLineId != guide::kNoHotId,
            "Pulled boundary e1 must emit physical PullLine feedback");

    std::size_t nPayload = 0, nPush = 0, nPull = 0;
    for (const auto& net : fb1.nets) {
        if (net.kind == guide::HotNetKind::Payload) ++nPayload;
        else if (net.kind == guide::HotNetKind::PushActivation) ++nPush;
        else if (net.kind == guide::HotNetKind::PullLine) ++nPull;
    }
    require(nPayload == 2 && nPush == 0 && nPull == 1,
            "Split physical nets must emit 2 Payload, 0 PushActivation (e0 plainStore, e1 Pull), 1 physical PullLine");
}

void testPhase5PhantomDeadWeightAndMegaNodeCalibration()
{
    core::Design design;
    auto& graph = design.createGraph("p5a_phantom_mega");
    design.markAsTop("p5a_phantom_mega");

    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType wide4k{core::ValueType::Logic, 4096, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};

    const auto clk = graph.createTemporaryValue(bit);
    const auto deadWideIn = graph.createTemporaryValue(wide4k);
    const auto hotIn = graph.createTemporaryValue(byte);
    graph.bindInputPort("clk", clk);
    graph.bindInputPort("dead_wide_in", deadWideIn);
    graph.bindInputPort("hot_in", hotIn);

    // 1. Dead wide (>2048b, opModeled == 0) op: MUST NOT get 0.05*opTicks phantom inflation!
    const auto deadWideOp = graph.createTemporaryOperation(grh::op::bitXor);
    graph.addOperand(deadWideOp, deadWideIn);
    graph.addOperand(deadWideOp, deadWideIn);
    graph.addResult(deadWideOp, graph.createTemporaryValue(wide4k));

    // 2. Dead normal op: nodeWorkloadMeanTicks must report 0.125 idle floor (NOT 1.0!).
    const auto deadSmallOp = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(deadSmallOp, clk);
    const auto deadSmallOut = graph.createTemporaryValue(bit);
    graph.addResult(deadSmallOp, deadSmallOut);

    // 3. Guarded wide-arg systemTask (256 operands) & sliceArray(4096b -> 8b) must NOT blow up Zen-4 cost!
    const auto sysOp = graph.createTemporaryOperation(sim::op::systemTask);
    for (int i = 0; i < 256; ++i)
        graph.addOperand(sysOp, hotIn);
    const auto sliceArrOp = graph.createTemporaryOperation(grh::op::sliceArray);
    graph.addOperand(sliceArrOp, deadWideIn);
    graph.addOperand(sliceArrOp, hotIn);
    graph.addResult(sliceArrOp, graph.createTemporaryValue(byte));

    const EvolutionFixture fx(graph);
    const std::vector<EvolutionFixture::FieldSpec> fields{};
    EvolutionFixture::BlockInput blk;
    blk.startEval = 100;
    blk.isVal = 0;
    blk.phases.resize(32);
    for (std::uint32_t k = 0; k < 32; ++k) {
        auto& p = blk.phases[k];
        p.evalIdx = 100 + k;
        p.pi[0] = 0; // clk constant 0
        p.pi[1] = 0; // dead_wide_in constant 0
        p.pi[2] = k + 1; // hot_in toggles every phase
    }
    const auto tracePath = fx.writeTrace("p5a_phantom.obs", fields, 64, {blk});

    guide::BoolDiffOptions opts8;
    opts8.traces = {{tracePath, 1.0}};
    opts8.portableScenarios = 16;
    opts8.targetTopology = guide::TargetTopology::forThreads(8, 8);
    const auto m8 = guide::GuideModelFixture::buildBoolDiff(graph, opts8);

    guide::BoolDiffOptions opts64 = opts8;
    opts64.targetTopology = guide::TargetTopology::forThreads(64, 8);
    const auto m64 = guide::GuideModelFixture::buildBoolDiff(graph, opts64);

    // A. Dead >2048b op must NOT have phantom 0.05*opTicks weight in nodeScenarioWeights!
    const std::array<core::OperationId, 1> deadWideArr{deadWideOp};
    std::array<std::uint64_t, 16> deadWideSc{};
    require(!m64.isOperationModeled(deadWideOp), "4096b op must be marked opModeled == 0");
    require(m64.nodeScenarioWeights(100, deadWideArr, deadWideSc) == 16, "deadWide scenario query failed");
    for (const auto w : deadWideSc)
        require(w == 1, "Dead opModeled==0 wide op must NOT inject 0.05*opTicks phantom weight");

    // B. Dead node workload mean ticks must be 0.125 (NOT 1.0)!
    const std::array<core::OperationId, 1> deadSmallArr{deadSmallOp};
    const auto deadMt = m64.nodeWorkloadMeanTicks(4, deadSmallArr, cost::ExecutionMode::EventDriven);
    require(approx(deadMt[0], 0.125, 1e-6), "Dead supernode workloadMeanTicks must be 0.125 ticks");

    // C. Guarded 256-arg systemTask & 4096b->8b sliceArray must have realistic bounded Zen-4 costs + localBody8==localBody64!
    require(m64.zen4OpBodyTicks(sysOp) <= 16.0 && approx(m8.zen4OpBodyTicks(sysOp), m64.zen4OpBodyTicks(sysOp), 1e-6),
            "Guarded wide-arg systemTask must NOT explode Zen-4 op cost");
    require(m64.zen4OpBodyTicks(sliceArrOp) <= 16.0 &&
                approx(m8.zen4OpBodyTicks(sliceArrOp), m64.zen4OpBodyTicks(sliceArrOp), 1e-6),
            "sliceArray(4096b -> 8b) must price element width (8b), not full backing array width!");
}

void testPhase6RisingCarryAndMultiWriterGuard()
{
    core::Design design;
    auto& graph = design.createGraph("p6a_rising_carry");
    design.markAsTop("p6a_rising_carry");

    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};

    const auto clk = graph.createTemporaryValue(bit);
    const auto din = graph.createTemporaryValue(byte);
    graph.bindInputPort("clk", clk);
    graph.bindInputPort("din", din);

    const auto edge = graph.createTemporaryOperation(sim::op::edgeDetect);
    graph.addOperand(edge, clk);
    graph.setAttr(edge, "edge", std::string("posedge"));
    const auto edgeV = graph.createTemporaryValue(bit);
    graph.addResult(edge, edgeV);

    const auto regDecl = graph.createOperation(grh::op::registerDecl, graph.internSymbol("r_hot"));
    graph.setAttr(regDecl, "width", std::int64_t{8});
    graph.setAttr(regDecl, "isSigned", false);

    // registerReadPort + comb op driven solely by r_hot (whose deltas occur on posedge -> scPlanesPre changes on falling!).
    const auto rd = graph.createTemporaryOperation(grh::op::registerReadPort);
    graph.setAttr(rd, "regSymbol", std::string("r_hot"));
    const auto rdV = graph.createTemporaryValue(byte);
    graph.addResult(rd, rdV);

    const auto comb = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(comb, rdV);
    const auto combV = graph.createTemporaryValue(byte);
    graph.addResult(comb, combV);
    graph.bindOutputPort("o_comb", combV);

    // Multi-writer supernode: 1 hot writer + 63 cold writers in ONE supernode.
    std::vector<core::OperationId> writers;
    writers.reserve(64);
    const auto cZero = graph.createTemporaryOperation(grh::op::constant);
    graph.setAttr(cZero, "constValue", std::string("1'b0"));
    const auto cZeroV = graph.createTemporaryValue(bit);
    graph.addResult(cZero, cZeroV);
    for (int i = 0; i < 64; ++i) {
        const auto wr = graph.createTemporaryOperation(sim::op::registerWritePort);
        graph.addOperand(wr, edgeV);
        graph.addOperand(wr, i == 0 ? edgeV : cZeroV);
        graph.addOperand(wr, i == 0 ? din : cZeroV);
        graph.setAttr(wr, "regSymbol", std::string("r_hot"));
        graph.setAttr(wr, "writerOrder", std::int64_t{i});
        writers.push_back(wr);
    }

    const EvolutionFixture fx(graph);
    const std::vector<EvolutionFixture::FieldSpec> fields{
        {"r_hot", 8, 1, 1, 0, 32, 64},
    };
    EvolutionFixture::BlockInput blk;
    blk.startEval = 100;
    blk.isVal = 0;
    blk.phases.resize(64);
    for (std::uint32_t k = 0; k < 64; ++k) {
        auto& p = blk.phases[k];
        p.evalIdx = 100 + k;
        p.pi[0] = k & 1u; // rising on odd k=1,3..63
        p.pi[1] = static_cast<std::uint64_t>((k / 2) + 1);
        if (k & 1u)
            p.deltas.push_back({0, 0, {static_cast<std::uint8_t>((k / 2) + 1)}});
    }
    const auto tr = fx.writeTrace("p6a_rising.obs", fields, 64, {blk});

    guide::BoolDiffOptions opts;
    opts.traces = {{tr, 1.0}};
    opts.portableScenarios = 16;
    opts.targetTopology = guide::TargetTopology::forThreads(64, 8);
    const auto model = guide::GuideModelFixture::buildBoolDiff(graph, opts);

    // 1. P6A rising-edge carry: BOTH registerReadPort AND register-driven comb MUST have ~1.0 rising activity,
    //    AND stale nodeScenarioWeights (post-invalidateEventNeeds/clone) MUST match fresh bit-for-bit!
    const std::array<core::OperationId, 1> rdArr{rd};
    const std::array<core::OperationId, 1> combArr{comb};
    const auto rdWa = model.nodeWorkloadActivity(rdArr);
    const auto combWa = model.nodeWorkloadActivity(combArr);
    require(rdWa.perWorkload[0] > 0.90 && combWa.perWorkload[0] > 0.90,
            "P6A: registerReadPort & register-driven comb must carry falling post-NBA transitions onto rising edge!");
    std::array<std::uint64_t, 16> freshRdSc{}, staleRdSc{}, freshCombSc{}, staleCombSc{};
    require(model.nodeScenarioWeights(4, rdArr, freshRdSc) == 16 &&
                model.nodeScenarioWeights(4, combArr, freshCombSc) == 16,
            "Fresh portable scenario query failed");
    auto staleModel = model;
    const auto combClone = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(combClone, rdV);
    const auto combCloneV = graph.createTemporaryValue(byte);
    graph.addResult(combClone, combCloneV);
    guide::inheritClonedRecords(staleModel, comb, combClone, combV, combCloneV);
    require(staleModel.portableScenariosStale(), "inheritClonedRecords must mark portable scenarios stale");
    require(staleModel.nodeScenarioWeights(4, rdArr, staleRdSc) == 16 &&
                staleModel.nodeScenarioWeights(4, combArr, staleCombSc) == 16,
            "Stale portable scenario query failed");
    for (std::size_t s = 0; s < 16; ++s) {
        require(freshRdSc[s] == staleRdSc[s] && freshCombSc[s] == staleCombSc[s],
                "P6A: stale nodeScenarioWeights fallback must match fresh falling->rising carry bit-for-bit!");
    }

    // 2. P6A multi-writer guard: 1 hot writer + 63 dead writers must NOT charge 64x full writer cost!
    const auto wrMt = model.nodeWorkloadMeanTicks(500, writers, cost::ExecutionMode::EventDriven);
    double sumAllWr = 0.0;
    for (auto w : writers) sumAllWr += model.zen4OpBodyTicks(w);
    require(wrMt[0] < sumAllWr * 0.25,
            "P6A: multi-writer supernode (1 hot + 63 dead) must price per-op guarded writers, not 64x full writes!");

    // 3. P6A-m6b: collectRisingActivityWords must align rising-edge activity & eliminate half-cycle aliasing,
    //    and cacheGroups >= 4 must enforce the 0.35 sparse-safe DirectFastPure floor while cacheGroups <= 2 keeps 0.0.
    std::vector<std::uint64_t> scratch;
    std::span<const std::uint64_t> rdBits;
    const std::size_t rdRisingSamples = model.collectRisingActivityWords(rdArr, scratch, rdBits);
    require(rdRisingSamples > 0 && rdRisingSamples < model.sampleCount(),
            "P6A-m6b: collectRisingActivityWords must pack rising-only samples (< total half-cycles)");
    std::size_t rdHits = 0;
    for (const auto w : rdBits)
        rdHits += static_cast<std::size_t>(std::popcount(w));
    require(static_cast<double>(rdHits) / static_cast<double>(rdRisingSamples) > 0.90,
            "P6A-m6b: rising-packed registerReadPort activity must match nodeWorkloadActivity (>0.90)!");

    // Sparse writer (writers[1], 0% activity) must be blocked from DirectFastPure on cacheGroups=8
    // even when options.minDirectActProb == 0.0, while hot rd (>90% activity) remains eligible!
    const std::array<core::OperationId, 1> coldWrArr{writers[1]};
    std::array<guide::ModelHotNodeDesc, 2> hotDescs{};
    hotDescs[0].staticCost = 10;
    hotDescs[0].members = rdArr;
    hotDescs[0].semanticFlags = guide::kHotPureD1D5 | guide::kHotDominantOnlyGate;
    hotDescs[1].staticCost = 10;
    hotDescs[1].members = coldWrArr;
    hotDescs[1].semanticFlags = guide::kHotPureD1D5 | guide::kHotDominantOnlyGate;

    guide::HotPlanBuildOptions opts64;
    opts64.workerThreads = 64;
    opts64.cacheGroups = 8;
    opts64.minDirectActProb = 0.0;
    const auto built64 = guide::buildHotClassificationProblem(model, hotDescs, {}, opts64);
    require(built64.problem.nodes.size() == 2 &&
                built64.problem.nodes[0].allowDirect &&
                !built64.problem.nodes[1].allowDirect,
            "P6A-m6b: cacheGroups>=4 must block cold (<0.48) DirectFastPure while keeping hot (>0.90) eligible!");

    guide::HotPlanBuildOptions opts16 = opts64;
    opts16.workerThreads = 16;
    opts16.cacheGroups = 2;
    const auto built16 = guide::buildHotClassificationProblem(model, hotDescs, {}, opts16);
    require(built16.problem.nodes.size() == 2 &&
                built16.problem.nodes[0].allowDirect &&
                !built16.problem.nodes[1].allowDirect,
            "P6A-m6b: cacheGroups==2 must block cold (<0.25) DirectFastPure while keeping hot (>0.90) eligible!");

    guide::HotPlanBuildOptions opts8 = opts64;
    opts8.workerThreads = 8;
    opts8.cacheGroups = 1;
    const auto built8 = guide::buildHotClassificationProblem(model, hotDescs, {}, opts8);
    require(built8.problem.nodes.size() == 2 &&
                built8.problem.nodes[0].allowDirect &&
                built8.problem.nodes[1].allowDirect,
            "P6A-m6b: cacheGroups==1 (8T) must preserve default minDirectActProb=0.0!");
}

void testPhase7HierRepCutModelApis()
{
    core::Design design;
    auto& graph = design.createGraph("p7a_hier_repcut");
    design.markAsTop("p7a_hier_repcut");

    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};

    const auto clk = graph.createTemporaryValue(bit);
    const auto din = graph.createTemporaryValue(byte);
    graph.bindInputPort("clk", clk);
    graph.bindInputPort("din", din);

    // 2 registers: r0 toggles in block 0 (first half), r1 toggles in block 1 (second half) -> anti-correlated bursts!
    const auto r0Decl = graph.createOperation(grh::op::registerDecl, graph.internSymbol("r0"));
    graph.setAttr(r0Decl, "width", std::int64_t{8});
    graph.setAttr(r0Decl, "isSigned", false);
    const auto r1Decl = graph.createOperation(grh::op::registerDecl, graph.internSymbol("r1"));
    graph.setAttr(r1Decl, "width", std::int64_t{8});
    graph.setAttr(r1Decl, "isSigned", false);

    const auto rd0 = graph.createTemporaryOperation(grh::op::registerReadPort);
    graph.setAttr(rd0, "regSymbol", std::string("r0"));
    const auto rd0V = graph.createTemporaryValue(byte);
    graph.addResult(rd0, rd0V);

    const auto rd1 = graph.createTemporaryOperation(grh::op::registerReadPort);
    graph.setAttr(rd1, "regSymbol", std::string("r1"));
    const auto rd1V = graph.createTemporaryValue(byte);
    graph.addResult(rd1, rd1V);

    const auto c0 = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(c0, rd0V);
    const auto c0V = graph.createTemporaryValue(byte);
    graph.addResult(c0, c0V);
    graph.bindOutputPort("o_c0", c0V);

    const auto c1 = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(c1, rd1V);
    const auto c1V = graph.createTemporaryValue(byte);
    graph.addResult(c1, c1V);
    graph.bindOutputPort("o_c1", c1V);

    const auto ev = graph.createTemporaryOperation(sim::op::edgeDetect);
    graph.addOperand(ev, clk);
    graph.setAttr(ev, "edge", std::string("posedge"));
    const auto evV = graph.createTemporaryValue(bit);
    graph.addResult(ev, evV);

    const auto w0 = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.setAttr(w0, "regSymbol", std::string("r0"));
    graph.setAttr(w0, "writerOrder", std::int64_t{0});
    graph.addOperand(w0, evV);
    graph.addOperand(w0, evV);
    graph.addOperand(w0, c0V);
    const auto w1 = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.setAttr(w1, "regSymbol", std::string("r1"));
    graph.setAttr(w1, "writerOrder", std::int64_t{0});
    graph.addOperand(w1, evV);
    graph.addOperand(w1, evV);
    graph.addOperand(w1, c1V);

    // 128 phases (2 blocks x 64 phases = 64 clock cycles): r0 active in blk0, r1 active in blk1.
    const EvolutionFixture fx(graph);
    const std::vector<EvolutionFixture::FieldSpec> fields{
        {"r0", 8, 1, 1, 0, 32, 64},
        {"r1", 8, 1, 1, 0, 32, 64},
    };
    EvolutionFixture::BlockInput blk0, blk1;
    blk0.startEval = 100;
    blk0.isVal = 0;
    blk0.phases.resize(64);
    blk1.startEval = 200;
    blk1.isVal = 0;
    blk1.phases.resize(64);
    for (std::uint32_t k = 0; k < 64; ++k) {
        auto& p0 = blk0.phases[k];
        p0.evalIdx = 100 + k;
        p0.pi[0] = k & 1u;
        p0.pi[1] = static_cast<std::uint64_t>((k / 2) + 1);
        if (k & 1u)
            p0.deltas.push_back({0, 0, {static_cast<std::uint8_t>((k / 2) + 1)}});

        auto& p1 = blk1.phases[k];
        p1.evalIdx = 200 + k;
        p1.pi[0] = k & 1u;
        p1.pi[1] = static_cast<std::uint64_t>((k / 2) + 1);
        if (k & 1u)
            p1.deltas.push_back({1, 0, {static_cast<std::uint8_t>((k / 2) + 1)}});
    }
    const auto tr = fx.writeTrace("p7a_repcut.obs", fields, 128, {blk0, blk1});

    guide::BoolDiffOptions opts;
    opts.traces = {{tr, 1.0}};
    opts.portableScenarios = 32;
    opts.targetTopology = guide::TargetTopology::forThreads(64, 8);
    auto model = guide::GuideModelFixture::buildBoolDiff(graph, opts);

    // 1. P7A.1: stateToggleRatePerCycle must normalize half-cycles -> ~0.50/cycle (NOT 0.25!).
    const double tr0 = model.stateToggleRatePerCycle(r0Decl);
    const double tr1 = model.stateToggleRatePerCycle(r1Decl);
    require(tr0 > 0.40 && tr0 < 0.60 && tr1 > 0.40 && tr1 < 0.60,
            "P7A.1: stateToggleRatePerCycle must normalize clocked half-cycles to per-cycle rate (~0.50)!");
    require(model.opLiveTicks(c0) > 0.0 && model.opWorkloadLiveTicks(c0)[0] > 0.0,
            "P7A.1: opLiveTicks & opWorkloadLiveTicks must be positive on active ops");

    // 2. P7A.1: RepCutScenarioTable must detect E[max_c T_c] burst-straggler amplification!
    //    Putting r0-cone (c0) on island 0 and r1-cone (c1) on island 1 gives balanced means (1.0x),
    //    yet anti-correlated bursts cause stragglerAmplification ~2.0x vs putting BOTH on 1 island
    //    or splitting symmetrically!
    const std::array<core::OperationId, 4> ops{rd0, c0, rd1, c1};
    const auto tbl = model.buildRepCutScenarioTable(ops, 32);
    require(tbl.numOps == 4 && tbl.numScenarios == 32,
            "P7A.1: buildRepCutScenarioTable must populate all ops and K=32 scenarios");
    std::vector<double> scAnti(2 * tbl.numScenarios, 0.0);
    std::vector<double> wlAnti(2 * 4, 0.0);
    // Island 0 gets {rd0, c0} (active first half); Island 1 gets {rd1, c1} (active second half).
    tbl.updateIsland(0, 0, true, scAnti, wlAnti);
    tbl.updateIsland(1, 0, true, scAnti, wlAnti);
    tbl.updateIsland(2, 1, true, scAnti, wlAnti);
    tbl.updateIsland(3, 1, true, scAnti, wlAnti);
    const auto mAnti = tbl.evaluateIslands(2, scAnti, wlAnti);
    require(mAnti.stragglerAmplification > 1.50,
            "P7A.1: anti-correlated islands must exhibit strong burst straggler amplification (>1.5x)!");
    // Symmetric split: Island 0 gets {rd0, rd1}, Island 1 gets {c0, c1} -> active together, ~1.0x!
    std::vector<double> scSym(2 * tbl.numScenarios, 0.0);
    std::vector<double> wlSym(2 * 4, 0.0);
    tbl.updateIsland(0, 0, true, scSym, wlSym);
    tbl.updateIsland(2, 0, true, scSym, wlSym);
    tbl.updateIsland(1, 1, true, scSym, wlSym);
    tbl.updateIsland(3, 1, true, scSym, wlSym);
    const auto mSym = tbl.evaluateIslands(2, scSym, wlSym);
    require(mSym.stragglerAmplification < 1.25 && mSym.expectedMakespan < mAnti.expectedMakespan,
            "P7A.1: balanced co-active islands must reduce E[max_c T_c] & stragglerAmplification!");

    // 3. P7A.2: Bulk clone inheritance (inheritClonedRecordsBatch) matches original records & scales cleanly!
    std::vector<guide::ClonedOpRecord> batch;
    batch.reserve(1024);
    for (int k = 0; k < 1024; ++k) {
        const auto cl = graph.createTemporaryOperation(grh::op::bitNot);
        graph.addOperand(cl, rd0V);
        const auto clV = graph.createTemporaryValue(byte);
        graph.addResult(cl, clV);
        batch.push_back({c0, cl, c0V, clV});
    }
    guide::inheritClonedRecordsBatch(model, batch);
    require(model.portableScenariosStale(), "P7A.2: inheritClonedRecordsBatch must mark portable scenarios stale");
    require(std::abs(model.opLiveTicks(batch.back().clone) - model.opLiveTicks(c0)) < 1e-6,
            "P7A.2: batch-cloned op must inherit exact opLiveTicks!");
    require(std::abs(model.toggleProb(batch.back().cloneResult) - model.toggleProb(c0V)) < 1e-6,
            "P7A.2: batch-cloned value must inherit exact toggleProb!");

    // 4. P7A.3: Physical coherence traffic estimator (optimalOrder packs hot 1B scalars onto shared 64B CLs!).
    std::vector<guide::ExportedStateTrafficDesc> exps;
    for (int k = 0; k < 64; ++k) {
        guide::ExportedStateTrafficDesc d;
        d.ownerLane = 0;
        d.ownerIsland = 0;
        d.byteSize = 1;
        d.readerIslandMask = (1ULL << 1) | (1ULL << 2);
        d.overrideToggleRate = (k < 32) ? 0.50 : 0.0;
        exps.push_back(d);
    }
    const auto coh = guide::estimateRepCutCoherenceTraffic(model, exps, 8, 8);
    require(coh.exportedScalars == 64 && coh.scalarCacheLines == 1,
            "P7A.3: 64x 1B exported scalars on lane 0 must pack into 1 physical 64B cache line!");
    require(coh.expectedRemoteClTransfers < coh.naiveScatteredRemoteCl * 0.15,
            "P7A.3: packed 64B cache line must dramatically reduce N_remoteCL vs scattered naive count!");

    // 5. P7A-m7c: dead individual op must report exact 0.0 live ticks (zero phantom +362k inflation!),
    //    and HotPlanBuildOptions::hierarchicalIsland=true disables Pull AND enforces 0.55 DirectFastPure floor
    //    (blocking BOTH dead 0.0 ops AND 0.50 half-rate ops while allowing 1.0 always-hot ops)!
    const auto deadOp = graph.createTemporaryOperation(grh::op::constant);
    graph.setAttr(deadOp, "constValue", std::string("8'h00"));
    const auto deadOpV = graph.createTemporaryValue(byte);
    graph.addResult(deadOp, deadOpV);
    const auto alwaysHot = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(alwaysHot, din);
    const auto alwaysHotV = graph.createTemporaryValue(byte);
    graph.addResult(alwaysHot, alwaysHotV);
    graph.bindOutputPort("o_hot", alwaysHotV);
    const auto deadModel = guide::GuideModelFixture::buildBoolDiff(graph, opts);
    require(deadModel.opLiveTicks(deadOp) == 0.0 && deadModel.opWorkloadLiveTicks(deadOp)[0] == 0.0,
            "P7A-m7b: dead individual op must report exact 0.0 live ticks!");
    const std::array<core::OperationId, 1> deadArr{deadOp};
    const auto deadTbl = deadModel.buildRepCutScenarioTable(deadArr, 32);
    require(deadTbl.opLiveBlend[0] == 0.0f && deadTbl.opWorkloadTicks[0] == 0.0f,
            "P7A-m7b: RepCutScenarioTable must report 0.0 live ticks for dead individual ops!");

    const std::array<core::OperationId, 1> hotArr{alwaysHot};
    const std::array<core::OperationId, 1> c0Arr{c0};
    std::array<guide::ModelHotNodeDesc, 3> hNodes{};
    hNodes[0].staticCost = 10;
    hNodes[0].members = hotArr;
    hNodes[0].semanticFlags = guide::kHotPureD1D5 | guide::kHotDominantOnlyGate;
    hNodes[1].staticCost = 10;
    hNodes[1].members = c0Arr; // ~0.50 half-rate activity -> must be blocked by 0.55 floor!
    hNodes[1].semanticFlags = guide::kHotPureD1D5 | guide::kHotDominantOnlyGate;
    hNodes[2].staticCost = 10;
    hNodes[2].members = deadArr;
    hNodes[2].semanticFlags = guide::kHotPureD1D5 | guide::kHotDominantOnlyGate;
    guide::ModelHotEdgeDesc hEdge;
    hEdge.producerNode = 0;
    hEdge.consumerNodes = {1};
    hEdge.remoteCcds = 4;
    hEdge.allowPull = true;
    hEdge.fallbackTable = true;
    hEdge.producerTaskId = 0;
    hEdge.producerCcdId = 0;
    hEdge.consumerTaskIds = {1};
    hEdge.consumerCcdIds = {1};
    hEdge.consumerPushTiers = {guide::HotPushTier::CrossCcdAtomic};
    hEdge.consumerFastReachable = {1};

    guide::HotPlanBuildOptions hOpts;
    hOpts.workerThreads = 64;
    hOpts.cacheGroups = 8;
    hOpts.hierarchicalIsland = true;
    const auto hBuilt = guide::buildHotClassificationProblem(deadModel, hNodes, std::span(&hEdge, 1), hOpts);
    require(hBuilt.problem.deliveryGroups.empty(),
            "P7A.3: hierarchicalIsland=true must disable PullGeneration even when cacheGroups=8!");
    require(hBuilt.problem.nodes.size() == 3 && hBuilt.problem.nodes[0].allowDirect &&
                !hBuilt.problem.nodes[1].allowDirect && !hBuilt.problem.nodes[2].allowDirect,
            "P7A-m7c: hierarchicalIsland=true must enforce 0.55 DirectFastPure floor (blocking 0.0 & 0.50 ops while allowing >=0.55 hot ops)!");

    // 6. P7A-m7d: RepCutScenarioTable wide-op tail compression + +0.35 scalar baseline,
    //    preserving uncompressed external calls (dpicCall/systemTask) and exact 0.0 dead ops!
    {
        core::Design d2;
        auto& g2 = d2.createGraph("p7d");
        d2.markAsTop("p7d");
        const core::LogicalType wide512{core::ValueType::Logic, 512, false, core::LogicDomain::TwoState, {}};
        const auto clk2 = g2.createValue(g2.internSymbol("clock"), bit);
        g2.bindInputPort("clock", clk2);
        const auto sIn = g2.createValue(g2.internSymbol("s_in"), byte);
        g2.bindInputPort("s_in", sIn);
        const auto wIn = g2.createValue(g2.internSymbol("w_in"), wide512);
        g2.bindInputPort("w_in", wIn);
        const auto deadW = g2.createValue(g2.internSymbol("dead_w"), wide512);
        g2.bindInputPort("dead_w", deadW);

        const auto pos2 = g2.createTemporaryOperation(sim::op::edgeDetect);
        g2.addOperand(pos2, clk2);
        g2.setAttr(pos2, "edge", std::string("posedge"));
        const auto pos2V = g2.createTemporaryValue(bit);
        g2.addResult(pos2, pos2V);

        const auto scalarOp = g2.createTemporaryOperation(grh::op::bitNot);
        g2.addOperand(scalarOp, sIn);
        const auto scalarV = g2.createTemporaryValue(byte);
        g2.addResult(scalarOp, scalarV);
        g2.bindOutputPort("o_s", scalarV);

        const auto wideOp = g2.createTemporaryOperation(grh::op::bitXor);
        g2.addOperand(wideOp, wIn);
        g2.addOperand(wideOp, wIn);
        const auto wideV = g2.createTemporaryValue(wide512);
        g2.addResult(wideOp, wideV);
        g2.bindOutputPort("o_w", wideV);

        const auto deadWideOp = g2.createTemporaryOperation(grh::op::bitNot);
        g2.addOperand(deadWideOp, deadW);
        const auto deadWideV = g2.createTemporaryValue(wide512);
        g2.addResult(deadWideOp, deadWideV);
        g2.bindOutputPort("o_dw", deadWideV);

        const auto dpiOp = g2.createTemporaryOperation(sim::op::dpicCall);
        g2.addOperand(dpiOp, pos2V);
        g2.addOperand(dpiOp, sIn);
        g2.setAttr(dpiOp, "targetImportSymbol", std::string("v_difftest_InstrCommit"));

        const EvolutionFixture fx2(g2);
        EvolutionFixture::BlockInput b2;
        b2.startEval = 100;
        b2.isVal = 0;
        b2.phases.resize(64);
        for (std::uint32_t k = 0; k < 64; ++k) {
            auto& ph = b2.phases[k];
            ph.evalIdx = 100 + k;
            ph.pi[0] = k & 1u;
            ph.pi[1] = static_cast<std::uint64_t>((k / 2) + 1);
            ph.pi[2] = static_cast<std::uint64_t>((k / 2) + 1);
            ph.pi[3] = 0;
        }
        const auto tr2 = fx2.writeTrace("p7d_calib.obs", {}, 64, {b2});
        guide::BoolDiffOptions o2;
        o2.traces = {{tr2, 1.0}};
        o2.portableScenarios = 16;
        o2.targetTopology = guide::TargetTopology::forThreads(64, 8);
        const auto m2 = guide::GuideModelFixture::buildBoolDiff(g2, o2);

        const double rawScalar = guide::estimateZen4OpCost(g2, scalarOp).bodyTicks;
        const double rawWide = guide::estimateZen4OpCost(g2, wideOp).bodyTicks;
        const double rawDpi = guide::estimateZen4OpCost(g2, dpiOp).bodyTicks;
        require(rawScalar < 2.0 && rawWide > 12.0 && rawDpi > 80.0,
                "P7A-m7d test setup: expected scalar<2, wide512>12, dpicCall>80 raw bodyTicks");

        const std::array<core::OperationId, 4> qOps{scalarOp, wideOp, deadWideOp, dpiOp};
        const auto t2 = m2.buildRepCutScenarioTable(qOps, 16);
        require(std::abs(static_cast<double>(t2.opActiveTicks[0]) - rawScalar) < 1e-3,
                "P8A-revert: scalar op must report raw Zen-4 bodyTicks in RepCutScenarioTable!");
        require(std::abs(static_cast<double>(t2.opActiveTicks[1]) - rawWide) < 1e-2,
                "P8A-revert: wide op must report raw Zen-4 bodyTicks in RepCutScenarioTable!");
        require(t2.opLiveBlend[2] == 0.0f && t2.opWorkloadTicks[2 * 4] == 0.0f,
                "P8A-revert: dead wide op must still report exact 0.0 live ticks!");
        require(std::abs(static_cast<double>(t2.opActiveTicks[3]) - rawDpi) < 1e-2,
                "P8A-revert: external dpicCall must report exact raw Zen-4 bodyTicks!");
    }
}

void testPhase8CalibrationAndJointCover()
{
    // 1. Stable region naming & FNV-1a key normalization across $, ., /
    require(guide::extractStableRegionName("SimTop$l_soc$core$backend$alu$r0", 4) == "SimTop$l_soc$core$backend",
            "P8A-1: extractStableRegionName depth=4 mismatch");
    require(guide::computeStableRegionKey("SimTop$l_soc$core$backend$r0", 4) ==
                guide::computeStableRegionKey("SimTop.l_soc/core$backend.r99", 4),
            "P8A-1: computeStableRegionKey must normalize separators deterministically");

    const auto calTmpDir = std::filesystem::temp_directory_path() / "grhsim-p8a-test";
    std::filesystem::create_directories(calTmpDir);
    const auto calMapPath = calTmpDir / "test.grhcalmap";
    const auto calPath = calTmpDir / "test.grhcal";

    // 2. GrhCalMap01 binary sidecar round-trip
    {
        guide::CalMapData cm;
        cm.header.graphFingerprint = 0x1122334455667788ULL;
        cm.header.semanticFingerprint = 0xABCDEF0123456789ULL;
        cm.header.scheduleFingerprint = 0x55AA55AA55AA55AAULL;
        cm.header.islands = 8;
        cm.header.lanesPerIsland = 8;
        cm.header.physicalCcds = 8;
        cm.header.lanesPerPhysicalCcd = 8;
        cm.regions.push_back({guide::computeStableRegionKey("SimTop$core$alu$r0", 3),
                              guide::computeStableRegionKey("SimTop$core$alu$r0", 2), "SimTop$core$alu"});
        cm.tasks.push_back({0, 0, 0, 0, 1, 0, 1, 0, 1});
        cm.regionEntries.push_back({0, 42, 12.5f, 6.25f});
        cm.featureEntries.push_back({guide::CalFeatureKind::LocalNotifyLines, 0, 0, 4.0f, 18.0f});
        require(guide::writeCalMap01(calMapPath, cm), "P8A-1: writeCalMap01 failed");
        guide::CalMapData rd;
        require(guide::readCalMap01(calMapPath, rd), "P8A-1: readCalMap01 failed");
        require(rd.header.semanticFingerprint == cm.header.semanticFingerprint &&
                    rd.header.islands == 8 && rd.regions.size() == 1 &&
                    rd.regions[0].name == "SimTop$core$alu" &&
                    rd.tasks.size() == 1 && rd.regionEntries.size() == 1 &&
                    rd.featureEntries.size() == 1 &&
                    std::abs(rd.regionEntries[0].expectedBodyTicks - 6.25f) < 1e-5f,
                "P8A-1: GrhCalMap01 round-trip data mismatch");
    }

    // Build a small multi-workload graph with:
    // - regA in region SimTop$core$hot$rA (active every rising edge, multiplier 1.8)
    // - regB in region SimTop$core$cold$rB (active half rising edges, multiplier 0.6)
    // - multi-fanout value (triggers NotificationLine aux term)
    // - degree-1 chain u -> v where v wakes more often than u (triggers Companion aux term)
    // - dead op (p = 0) & identical/disjoint/asymmetric covers for JointActivityWorkspace
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};

    const auto mkIn = [&](std::string_view name, core::LogicalType ty) {
        const auto v = graph.createValue(graph.internSymbol(name), ty);
        graph.bindInputPort(name, v);
        return v;
    };
    const auto clk = mkIn("clock", bit);
    const auto aIn = mkIn("a_in", byte);   // toggles every rising edge
    const auto bIn = mkIn("b_in", byte);   // toggles on first half of rising edges
    const auto cIn = mkIn("c_in", byte);   // toggles on second half of rising edges (disjoint from bIn!)
    const auto dIn = mkIn("d_in", byte);   // never toggles (dead!)
    const auto eIn = mkIn("e_in", byte);   // toggles on all rising edges EXCEPT 1 (high Jaccard with aIn!)

    const auto pos = graph.createTemporaryOperation(sim::op::edgeDetect);
    graph.addOperand(pos, clk);
    graph.setAttr(pos, "edge", std::string("posedge"));
    const auto posV = graph.createTemporaryValue(bit);
    graph.addResult(pos, posV);

    const auto constOne = graph.createTemporaryOperation(grh::op::constant);
    graph.setAttr(constOne, "constValue", std::string("1'b1"));
    const auto constOneV = graph.createTemporaryValue(bit);
    graph.addResult(constOne, constOneV);

    // Multi-consumer op on aIn -> 3 consumers (tests NotificationLine aux term)
    const auto hotFan = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(hotFan, aIn);
    const auto hotFanV = graph.createTemporaryValue(byte);
    graph.addResult(hotFan, hotFanV);

    const auto regA = graph.createOperation(grh::op::registerDecl, graph.internSymbol("SimTop$core$hot$rA"));
    graph.setAttr(regA, "width", std::int64_t{8});
    graph.setAttr(regA, "isSigned", false);
    const auto wrA = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.addOperand(wrA, posV);
    graph.addOperand(wrA, constOneV);
    graph.addOperand(wrA, hotFanV);
    graph.setAttr(wrA, "regSymbol", std::string("SimTop$core$hot$rA"));

    // Degree-1 chain: chainU (depends on bIn, p=0.5) -> chainV (depends on chainU & aIn, p=1.0)
    const auto chainU = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(chainU, bIn);
    const auto chainUV = graph.createTemporaryValue(byte);
    graph.addResult(chainU, chainUV);

    const auto chainV = graph.createTemporaryOperation(grh::op::bitXor);
    graph.addOperand(chainV, chainUV);
    graph.addOperand(chainV, hotFanV);
    const auto chainVV = graph.createTemporaryValue(byte);
    graph.addResult(chainV, chainVV);
    graph.bindOutputPort("out_v", chainVV);

    const auto fanConsumer2 = graph.createTemporaryOperation(grh::op::add);
    graph.addOperand(fanConsumer2, hotFanV);
    graph.addOperand(fanConsumer2, hotFanV);
    const auto fanConsumer2V = graph.createTemporaryValue(byte);
    graph.addResult(fanConsumer2, fanConsumer2V);
    graph.bindOutputPort("out_fc2", fanConsumer2V);

    // Cold region regB + disjoint op + dead op + near-identical op
    const auto opB = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(opB, bIn);
    const auto opBV = graph.createTemporaryValue(byte);
    graph.addResult(opB, opBV);
    const auto regB = graph.createOperation(grh::op::registerDecl, graph.internSymbol("SimTop$core$cold$rB"));
    graph.setAttr(regB, "width", std::int64_t{8});
    graph.setAttr(regB, "isSigned", false);
    const auto wrB = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.addOperand(wrB, posV);
    graph.addOperand(wrB, constOneV);
    graph.addOperand(wrB, opBV);
    graph.setAttr(wrB, "regSymbol", std::string("SimTop$core$cold$rB"));

    const auto opC = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(opC, cIn);
    const auto opCV = graph.createTemporaryValue(byte);
    graph.addResult(opC, opCV);
    graph.bindOutputPort("out_c", opCV);

    const auto opDead = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(opDead, dIn);
    const auto opDeadV = graph.createTemporaryValue(byte);
    graph.addResult(opDead, opDeadV);
    graph.bindOutputPort("out_d", opDeadV);

    const auto opNearHot = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(opNearHot, eIn);
    const auto opNearHotV = graph.createTemporaryValue(byte);
    graph.addResult(opNearHot, opNearHotV);
    graph.bindOutputPort("out_e", opNearHotV);

    // 2 workloads (64 phases each = 32 rising edges each)
    const EvolutionFixture fx(graph);
    auto makeTrace = [&](std::string_view name) {
        EvolutionFixture::BlockInput blk;
        blk.startEval = 100;
        blk.isVal = 0;
        blk.phases.resize(64);
        for (std::uint32_t k = 0; k < 64; ++k) {
            auto& ph = blk.phases[k];
            ph.evalIdx = 100 + k;
            ph.pi[0] = k & 1u;
            const std::uint32_t r = k / 2;
            ph.pi[1] = r + 1;                      // aIn: every rising edge
            ph.pi[2] = (r < 16) ? (r + 1) : 16;    // bIn: first 16 rising edges
            ph.pi[3] = (r >= 16) ? (r - 15) : 0;   // cIn: last 16 rising edges (disjoint from bIn!)
            ph.pi[4] = 0;                          // dIn: dead!
            ph.pi[5] = (r < 31) ? (r + 1) : 31;    // eIn: 31/32 rising edges (Jaccard 31/32 with aIn!)
        }
        return fx.writeTrace(name, {}, 64, {blk});
    };
    const auto tr1 = makeTrace("p8_wl1.obs");
    const auto tr2 = makeTrace("p8_wl2.obs");

    guide::BoolDiffOptions opts;
    opts.traces = {{tr1, 0.6}, {tr2, 0.4}};
    opts.portableScenarios = 32;
    opts.targetTopology = guide::TargetTopology::forThreads(64, 8);
    opts.guideUse = guide::GuideUse::PlacementOnly;
    auto model = guide::GuideModelFixture::buildBoolDiff(graph, opts);

    // 3. Write & load GrhRegionCalibration01, verify provenance rejection + valid load + clone conservation
    guide::RegionCalibrationData cal;
    cal.semanticFingerprint = 0x12345678ULL;
    cal.sourceThreads = 8;
    cal.sourceIslands = 1;
    cal.sourcePhysicalCcds = 1;
    cal.priors.localNotifyRunTicks = 2.5;
    cal.priors.localNotifyLineTicks = 5.0;
    cal.priors.boundaryCompareTicks = 1.0;
    cal.regions.push_back({guide::computeStableRegionKey("SimTop$core$hot$rA", 3),
                           guide::computeStableRegionKey("SimTop$core$hot$rA", 2),
                           1.8f, 0.05f, 20.0f, "SimTop$core$hot"});
    cal.regions.push_back({guide::computeStableRegionKey("SimTop$core$cold$rB", 3),
                           guide::computeStableRegionKey("SimTop$core$cold$rB", 2),
                           0.6f, 0.05f, 20.0f, "SimTop$core$cold"});
    for (const auto* invalid : {"", "#provenance threads=8junk\nS\t1\t1\tstate", "S\tnan\t1\tstate",
                                "S\t1\t-1\tstate", "R\t1\t2\t1\t0", "#priors localNotifyRun=inf"}) {
        std::ofstream(calPath) << "#GrhRegionCalibration01\n" << invalid << '\n';
        const auto rejected = guide::GuideModelFixture::calibrate(model, graph, calPath, {});
        require(!rejected.valid && !model.hasSiliconCalibration(), "Accepted malformed calibration data");
    }
    require(guide::writeRegionCalibration01(calPath, cal), "P8A-1: writeRegionCalibration01 failed");

    // Provenance mismatch must be rejected when requireSemanticMatch=true
    guide::SiliconCalibrationOptions badOpts;
    badOpts.requireSemanticMatch = true;
    badOpts.expectedSemanticFingerprint = 0xDEADBEEFULL;
    const auto badSt = guide::GuideModelFixture::calibrate(model, graph, calPath, badOpts);
    require(!badSt.valid && !model.hasSiliconCalibration(),
            "P8A-1: loadSiliconCalibration must reject incompatible semantic fingerprint!");

    // Valid load with trust=1.0
    const double rawWrA = model.zen4OpBodyTicks(wrA);
    const double rawWrB = model.zen4OpBodyTicks(wrB);
    const double rawOpB = model.zen4OpBodyTicks(opB);
    guide::SiliconCalibrationOptions okOpts;
    okOpts.requireSemanticMatch = true;
    okOpts.expectedSemanticFingerprint = 0x12345678ULL;
    const auto okSt = guide::GuideModelFixture::calibrate(model, graph, calPath, okOpts);
    require(okSt.valid && model.hasSiliconCalibration() && okSt.stateDeclsMatched == 2,
            "P8A-1: valid silicon calibration load failed");
    require(std::abs(model.calibratedBodyTicks(wrA) - rawWrA * 1.8) < 1e-3 &&
                std::abs(model.calibratedBodyTicks(wrB) - rawWrB * 0.6) < 1e-3 &&
                std::abs(model.calibratedBodyTicks(opB) - rawOpB * 0.6) < 1e-3,
            "P8A-1: calibratedBodyTicks must apply region multipliers to writers & backward combinational cones!");

    // Strict clone conservation: cloned op must keep FULL calibratedBodyTicks (never halved!)
    const auto cloneOpB = graph.createTemporaryOperation(grh::op::bitNot);
    graph.addOperand(cloneOpB, bIn);
    const auto cloneOpBV = graph.createTemporaryValue(byte);
    graph.addResult(cloneOpB, cloneOpBV);
    std::array<guide::ClonedOpRecord, 1> clones{{{opB, cloneOpB, opBV, cloneOpBV}}};
    guide::inheritClonedRecordsBatch(model, clones);
    require(std::abs(model.calibratedBodyTicks(cloneOpB) - model.calibratedBodyTicks(opB)) < 1e-5,
            "P8A-1: clone conservation violated — replica must inherit full calibratedBodyTicks!");

    // 4. P8A-2: Execution-region RepCutScenarioTable auxiliary notification + companion terms & incremental updates
    const std::array<core::OperationId, 6> regionOps{hotFan, chainU, chainV, fanConsumer2, wrA, opB};
    guide::RepCutCostOptions rcOpts;
    rcOpts.scenarios = 32;
    rcOpts.physicalNotifications = true;
    rcOpts.provisionalCover = true;
    rcOpts.siliconCalibration = true;
    const auto tbl = model.buildRepCutScenarioTable(graph, regionOps, rcOpts);
    require(!tbl.auxiliaryTerms.empty() && tbl.termOffsets.size() == regionOps.size() + 1,
            "P8A-2: RepCutScenarioTable must emit physical notification & companion auxiliary terms!");
    // hotFan (index 0) has 3 consumers -> NotificationLine aux term => estimatedLiveCost > opLiveBlend!
    require(tbl.estimatedLiveCost(0) > static_cast<double>(tbl.opLiveBlend[0]) + 0.5,
            "P8A-2: multi-consumer toggling op must include physical notification scatter in estimatedLiveCost!");
    // chainU (index 1) has sole consumer chainV (p=1.0 vs p=0.5) -> Companion aux term => estimatedLiveCost > opLiveBlend!
    require(tbl.estimatedLiveCost(1) > static_cast<double>(tbl.opLiveBlend[1]) + 0.1,
            "P8A-2: degree-1 chain producer must include companion execution cost in estimatedLiveCost!");
    // Verify incremental updateIsland add/remove symmetry & agreement with estimatedLiveCost
    std::vector<double> scT(2 * tbl.numScenarios, 0.0);
    std::vector<double> wlT(2 * 4, 0.0);
    double sumEst = 0.0;
    for (std::size_t i = 0; i < regionOps.size(); ++i) {
        tbl.updateIsland(i, 0, true, scT, wlT);
        sumEst += tbl.estimatedLiveCost(i);
    }
    require(std::abs(wlT[3] - sumEst) < 1e-3,
            "P8A-2: incremental updateIsland workload total must exactly equal sum(estimatedLiveCost)!");
    for (std::size_t i = 0; i < regionOps.size(); ++i)
        tbl.updateIsland(i, 0, false, scT, wlT);
    require(std::abs(wlT[3]) < 1e-4,
            "P8A-2: removing all ops via updateIsland must cancel both body and auxiliary terms cleanly!");

    // 5. P8A-3: JointActivityWorkspace (decoupled from forStructuralPacking(), exact O(1) caps & scoring)
    require(model.forStructuralPacking().sampleCount() == 0 && model.supportsJointActivityCover(),
            "P8A-3: supportsJointActivityCover() must work even when GuideUse==PlacementOnly!");
    guide::JointCoverOptions jcOpts;
    jcOpts.maxCompanionRatio = 0.05;
    jcOpts.minimumGainTicks = 0.5;
    jcOpts.requireEveryWorkload = true;
    jcOpts.protectColdMembers = true;
    auto ws = model.makeJointActivityWorkspace(jcOpts);
    require(ws.valid() && ws.workloadCount() == 2, "P8A-3: JointActivityWorkspace init failed");

    const std::array<core::OperationId, 1> arrHot{hotFan};
    const std::array<core::OperationId, 1> arrNear{opNearHot};
    const std::array<core::OperationId, 1> arrB{opB};
    const std::array<core::OperationId, 1> arrC{opC};
    const std::array<core::OperationId, 1> arrDead{opDead};
    const auto idHot1 = ws.makeCover(arrHot, 10.0);
    const auto idHot2 = ws.makeCover(arrHot, 10.0);
    const auto idNearSmall = ws.makeCover(arrNear, 10.0);
    const auto idNearHuge = ws.makeCover(arrNear, 2000.0);
    const auto idB = ws.makeCover(arrB, 10.0);
    const auto idC = ws.makeCover(arrC, 10.0);
    const auto idDead = ws.makeCover(arrDead, 10.0);

    // Identical masks -> 0 companion penalty & profitable
    guide::JointMergeContext ctx;
    ctx.dispatchCheckTicks = 2.0;
    ctx.dispatchEnterTicks = 2.5;
    const auto scSame = ws.scoreMerge(idHot1, idHot2, ctx);
    require(scSame.respectsCaps && scSame.profitable && scSame.companionPenalty[0] == 0.0,
            "P8A-3: identical activity masks must have 0 companion penalty and be profitable!");

    // Disjoint masks (bIn vs cIn) -> full companion penalty & rejected!
    const auto stDisj = ws.compare(idB, idC, 0);
    require(stDisj.both == 0 && stDisj.onlyLeft > 0 && stDisj.onlyRight > 0,
            "P8A-3: disjoint masks must report both==0 and positive onlyLeft/onlyRight!");
    const auto scDisj = ws.scoreMerge(idB, idC, ctx);
    require(!scDisj.respectsCaps && !scDisj.profitable && scDisj.companionPenalty[0] > 5.0,
            "P8A-3: disjoint covers must fail union caps and be rejected!");

    // Dead cover (p=0) must NEVER absorb a hot cover!
    require(!ws.respectsUnionCaps(idDead, idHot1),
            "P8A-3: dead p=0 cover must NEVER merge with active cover!");

    // Asymmetric body costs at identical Jaccard (31/32): small body profitable, huge 2000t body rejected!
    const auto scSmall = ws.scoreMerge(idHot1, idNearSmall, ctx);
    const auto scHuge = ws.scoreMerge(idHot1, idNearHuge, ctx);
    require(scSmall.profitable && !scHuge.profitable,
            "P8A-3: asymmetric body cost must accept small near-identical cover and reject 2000t cover!");

    // Repeated merge preserves exact bitwise union & min cap + Wave 8.2 helper APIs
    ws.reserveCovers(32);
    require(ws.isAlwaysCold(idDead) && !ws.isAlwaysCold(idHot1),
            "P8A-3: isAlwaysCold() must classify dead vs active covers accurately!");
    require(ws.meanWakeProb(idHot1) > 0.95 && ws.meanWakeProb(idDead) == 0.0,
            "P8A-3: meanWakeProb() must reflect weighted multi-WL activity!");
    require(ws.signatureHash(idHot1) == ws.signatureHash(idHot2) &&
                ws.signatureHash(idHot1) != ws.signatureHash(idB),
            "P8A-3: signatureHash() must match for identical covers and distinguish distinct covers!");
    const auto idMerged = ws.merge(idHot1, idNearSmall);
    require(ws.cover(idMerged).memberCount == 2 &&
                ws.cover(idMerged).hits[0] == ws.cover(idHot1).hits[0] &&
                ws.cover(idMerged).maxUnion[0] <= std::min(ws.cover(idHot1).maxUnion[0],
                                                           ws.cover(idNearSmall).maxUnion[0]) + 1e-9,
            "P8A-3: merged cover must preserve exact bitwise OR hits and inductive min union cap!");
}

void testEvolutionAndBoolDiffPass()
{
    using namespace wolvrix::lib::transform::guide;
    namespace grh = wolvrix::lib::dialect::grh;
    namespace sim = wolvrix::lib::dialect::grhsim;

    core::Design design;
    core::Graph& graph = design.createGraph("evolution_top");
    design.markAsTop("evolution_top");
    const core::LogicalType bit{core::ValueType::Logic, 1, false, core::LogicDomain::TwoState, {}};
    const core::LogicalType byte{core::ValueType::Logic, 8, false, core::LogicDomain::TwoState, {}};

    const auto mkIn = [&](std::string_view name, core::LogicalType ty) {
        const auto v = graph.createValue(graph.internSymbol(name), ty);
        graph.bindInputPort(name, v);
        return v;
    };
    // Create 10 inputs so the last two sit beyond the first eight inputs.
    const auto clk = mkIn("clock", bit);
    for (int i = 0; i < 7; ++i) (void)mkIn("pad_" + std::to_string(i), bit);
    const auto hotIn = mkIn("hot_in_late", byte);
    const auto coldIn = mkIn("cold_in_late", byte);

    const auto posDet = graph.createTemporaryOperation(sim::op::edgeDetect);
    graph.addOperand(posDet, clk);
    graph.setAttr(posDet, "edge", std::string("posedge"));
    const auto posPulse = graph.createTemporaryValue(bit);
    graph.addResult(posDet, posPulse);

    const auto regHot = graph.createOperation(grh::op::registerDecl, graph.internSymbol("core$reg_hot"));
    graph.setAttr(regHot, "width", std::int64_t{8});
    graph.setAttr(regHot, "isSigned", false);
    const auto regCold = graph.createOperation(grh::op::registerDecl, graph.internSymbol("core$reg_cold"));
    graph.setAttr(regCold, "width", std::int64_t{8});
    graph.setAttr(regCold, "isSigned", false);

    const auto hotAdd = graph.createTemporaryOperation(grh::op::add);
    graph.addOperand(hotAdd, hotIn);
    graph.addOperand(hotAdd, hotIn);
    const auto hotAddVal = graph.createTemporaryValue(byte);
    graph.addResult(hotAdd, hotAddVal);

    const auto coldAdd = graph.createTemporaryOperation(grh::op::add);
    graph.addOperand(coldAdd, coldIn);
    graph.addOperand(coldAdd, coldIn);
    const auto coldAddVal = graph.createTemporaryValue(byte);
    graph.addResult(coldAdd, coldAddVal);

    const auto wrHot = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.addOperand(wrHot, posPulse);
    graph.addOperand(wrHot, clk);
    graph.addOperand(wrHot, hotAddVal);
    graph.setAttr(wrHot, "regSymbol", std::string("core$reg_hot"));

    const auto wrCold = graph.createTemporaryOperation(sim::op::registerWritePort);
    graph.addOperand(wrCold, posPulse);
    graph.addOperand(wrCold, clk);
    graph.addOperand(wrCold, coldAddVal);
    graph.setAttr(wrCold, "regSymbol", std::string("core$reg_cold"));

    const auto tmpDir = std::filesystem::temp_directory_path() / "grhsim_test_evolution";
    std::filesystem::create_directories(tmpDir);
    const auto tracePath = tmpDir / "sample.obs";
    {
        std::ofstream out(tracePath, std::ios::binary | std::ios::trunc);
        require(out.good(), "Cannot create Evolution trace");
        const auto wU32 = [&](std::uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
        const auto wU64 = [&](std::uint64_t v) { out.write(reinterpret_cast<const char*>(&v), 8); };
        out.write("EvoObs01", 8);
        wU32(2); wU32(3); wU32(1);
        // Input table (named, including >8th input port "hot_in_late" and "cold_in_late")
        const std::array<std::pair<std::string_view, std::uint32_t>, 3> ins{{
            {"clock", 1u}, {"hot_in_late", 8u}, {"cold_in_late", 8u}
        }};
        for (const auto& [name, w] : ins) {
            wU32(static_cast<std::uint32_t>(name.size()));
            wU32(w);
            out.write(name.data(), static_cast<std::streamsize>(name.size()));
        }
        // State table
        const std::array<std::string_view, 2> sts{"core$reg_hot", "core$reg_cold"};
        for (const auto name : sts) {
            wU32(static_cast<std::uint32_t>(name.size()));
            wU32(8u); wU32(1u); wU32(1u); wU32(0u);
            out.write(name.data(), static_cast<std::streamsize>(name.size()));
        }
        const double rates[] = {0.5, 0.0};
        out.write(reinterpret_cast<const char*>(rates), sizeof(rates));
        out.put(100); out.put(100);
        // Block 0: 64 phases
        wU64(0); wU64(64); wU64(0);
        wU32(0); // nzCnt = 0
        for (std::uint32_t k = 0; k < 64; ++k) {
            wU64(k);
            // piCnt = 2 (clock + hot_in_late)
            wU32(2);
            wU32(0); wU64(k & 1u);
            wU32(1); wU64((k / 2u) & 0xffu);
            // delta on reg_hot on odd phases
            if (k & 1u) {
                wU32(1);
                wU32(0); wU32(0); wU32(1);
                const std::uint8_t byteVal = static_cast<std::uint8_t>((k * 3u) & 0xffu);
                out.write(reinterpret_cast<const char*>(&byteVal), 1);
            } else {
                wU32(0);
            }
        }
        require(out.good(), "Failed writing Evolution trace");
    }

    // Verify pass CLI accepts -source=bool-diff -evolution-observations=PATH[:WEIGHT]
    const std::string traceArg1 = "-evolution-observations=" + tracePath.string() + ":0.7";
    const std::string traceArg2 = "-evolution-observations=" + tracePath.string() + ":0.3";
    std::vector<std::string_view> args{
        "-top=evolution_top", "-source=bool-diff", traceArg1, traceArg2,
        "-sketch-phases=64", "-cold-floor=0.02", "-guide-use=placement-only"
    };
    const auto scenarioCount = [&] {
        core::SessionStore session;
        runGuidePass(design, session, args);
        return core::requireSessionValue<Model>(&session, modelSessionKey(graph)).scenarioCount();
    };
    require(scenarioCount() == 0, "BoolDiff must default to no portable scenarios");
    args.push_back("-portable-scenarios=16");
    require(scenarioCount() == 16, "Guide pass must publish 16 portable scenarios");
    args.back() = "-portable-scenarios=0";
    require(scenarioCount() == 0, "Explicit zero must disable portable scenarios");
    args.back() = "-portable-scenarios=256";
    require(scenarioCount() > 0, "Guide must accept the upper bound with fewer available transitions");

    // Verify invalid argument rejection
    {
        std::string badErr;
        const std::array<std::string_view, 1> noTrace{"-source=bool-diff"};
        require(makeGuideModelPass(noTrace, badErr) == nullptr, "bool-diff without trace must fail");
        const std::array<std::string_view, 2> badFloor{"-source=bool-diff", "-cold-floor=1.5"};
        require(makeGuideModelPass(badFloor, badErr) == nullptr, "out-of-range cold-floor must fail");
        for (const auto value : {"", "-1", "+1", " 1", "1.5", "16x", "257", "18446744073709551616"}) {
            const auto invalid = std::string("-portable-scenarios=") + value;
            args.back() = invalid;
            badErr.clear();
            require(!makeGuideModelPass(args, badErr) && badErr.find("0..256") != std::string::npos,
                    "Guide must diagnose invalid " + invalid);
        }
        const std::string_view duplicate[]{traceArg1, "-portable-scenarios=0", "-portable-scenarios=1"};
        require(!makeGuideModelPass(duplicate, badErr), "Duplicate scenario count must fail");
        const std::string_view predefined[]{"-source=predefined", "-portable-scenarios=16"};
        require(!makeGuideModelPass(predefined, badErr), "Portable scenarios require BoolDiff");
    }

    // Verify direct Model::buildBoolDiff accuracy on >8th input port
    BoolDiffOptions opts;
    opts.traces.push_back({tracePath, 1.0});
    opts.sketchPhases = 64;
    opts.coldFloor = 0.02;
    const Model model = GuideModelFixture::buildBoolDiff(graph, opts);
    require(model.sampleCount() == 64, "Evolution must report 64 samples");
    require(model.toggleProb(hotIn) > 0.25, "Evolution must bind named >8th input port hot_in_late");
    require(model.toggleProb(coldIn) == 0.0, "Evolution cold_in_late must stay 0");
    require(model.stateToggleRatePerCycle(regHot) > 0.2, "Evolution reg_hot must show active toggle rate");
    require(model.stateToggleRatePerCycle(regCold) == 0.0, "Evolution reg_cold must show 0 toggle rate");

    // Verify malformed magic / oversized header throws cleanly
    const auto badPath = tmpDir / "bad.obs";
    {
        std::ofstream out(badPath, std::ios::binary | std::ios::trunc);
        out.write("BadMagic", 8);
    }
    bool threw = false;
    try {
        BoolDiffOptions badOpts;
        badOpts.traces.push_back({badPath, 1.0});
        (void)GuideModelFixture::buildBoolDiff(graph, badOpts);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    require(threw, "Malformed Evolution magic must throw runtime_error");
    std::filesystem::remove_all(tmpDir);
}

} // namespace

int main()
{
    try {
        testEmptyModel();
        testSampleQueries();
        testStaticSizes();
        testGuidePass();
        testPredefinedGuidePass();
        testSampledGuidePass();
        testSameActivityPartition();
        testSameActivityPrivateReservation();
        testSplitActivityPartition(false);
        testSplitActivityPartition(true);
        testBoolDiffCoreAndMultiWorkload();
        testBoolDiffTailBitMasking();
        testComputeDynamicLevels();
        testRdtscWeightsAndBlending();
        testWave5PhaseConditionalAndPortableScenarios();
        testWave51PhysicalCostAndTemporalPredictor();
        testV050WordOpsBoolDiffAndSizes();
        testHotClassificationExactMinCut();
        testPhase3HotClassificationBuilderAndAbi();
        testPhase4JointFeedbackAndRepCutClosure();
        testPhase5PhantomDeadWeightAndMegaNodeCalibration();
        testPhase6RisingCarryAndMultiWriterGuard();
        testPhase7HierRepCutModelApis();
        testPhase8CalibrationAndJointCover();
        testEvolutionAndBoolDiffPass();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
