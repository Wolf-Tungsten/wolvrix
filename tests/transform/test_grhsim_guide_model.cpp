#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/model.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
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

namespace {

namespace core = wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace transform = wolvrix::lib::transform;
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
    const std::string_view options[]{"-source=predefined"};
    runGuidePass(design, session, options);
    const auto& model = core::requireSessionValue<guide::Model>(&session, guide::modelSessionKey(graph));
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
    const auto option = "-sample-signatures=" + input.prefix().string();
    const std::string_view args[]{"-top=top", option};
    core::SessionStore session;
    runGuidePass(design, session, args);
    const auto& model = core::requireSessionValue<guide::Model>(&session, guide::modelSessionKey(graph));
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
        guide::Model::load(graph, input.prefix());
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
    const auto model = guide::Model::load(graph, fixture.prefix());

    const auto run = [&](bool enabled, const guide::Model& guideModel) {
        partition::Schedule schedule;
        schedule.sameActivity = enabled;
        schedule.partitionMode = partition::PartitionMode::Equal;
        schedule.cones = partition::classifyCones(graph, 1, true);
        partition::coarsenGraph(graph, schedule, 1);
        partition::partitionGraph(graph, schedule, 1, nullptr, guideModel);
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
    const auto model = guide::Model::load(graph, fixture.prefix());
    const auto run = [&](bool reserve) {
        partition::Schedule schedule;
        schedule.capacity = 2;
        schedule.partitionMode = partition::PartitionMode::Equal;
        schedule.sameActivity = true;
        schedule.activityReservePrivate = reserve;
        schedule.cones = partition::classifyCones(graph, 1, true);
        partition::coarsenGraph(graph, schedule, 1);
        partition::partitionGraph(graph, schedule, 1, nullptr, model);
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
    const auto model = guide::Model::load(graph, fixture.prefix());

    const auto run = [&](bool enabled, const guide::Model& guideModel,
                         std::size_t minimum = partition::defaultSplitActivityMinMembers) {
        partition::Schedule schedule;
        schedule.sameActivity = true;
        schedule.splitActivity = enabled;
        schedule.splitActivityMinMembers = minimum;
        schedule.cones = partition::classifyCones(graph, 1, true);
        partition::coarsenGraph(graph, schedule, 1);
        partition::partitionGraph(graph, schedule, 1, nullptr, guideModel);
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
        const auto overlapping = run(true, guide::Model::load(graph, fixture.prefix()));
        require(overlapping.nodes.size() == 1 && overlapping.partitionMetrics.splitActivity->positive == 0,
                "Extra unit entries must outweigh the small saving for overlapping signatures");
    }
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
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
