#include "grhsim_partition_fixture.hpp"
#include "transform/grhsim/nba-schedule.hpp"

namespace {
using namespace partition_test;
using wolvrix::lib::core::Design;
using wolvrix::lib::core::OperationId;
using wolvrix::lib::core::SessionStore;
namespace grh = wolvrix::lib::dialect::grh::op;

void schedule(Fixture& fixture, std::string_view capacity = "-max-supernode-nodes=2",
              std::string_view scalarWrites = "-fold-scalar-writes=0") {
    fixture.convert();
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session, {capacity});
    run(fixture.design, "split-compute-nba", fixture.session, {scalarWrites});
}

std::size_t position(Fixture& fixture, OperationId op) {
    const auto& nodes = sim::requireNbaSchedule(&fixture.session, fixture.graph).compute;
    const auto key = owner(fixture.graph, op).at(1);
    return std::ranges::find(nodes, key, &sim::ComputeSupernode::owner) - nodes.begin();
}

void shiftChain() {
    Fixture fixture;
    const auto clock = fixture.input("clock");
    const auto en = fixture.constant(1, "1'b1");
    const auto input = fixture.input("data", 8);
    const auto a = fixture.state("a", 8);
    const auto b = fixture.state("b", 8);
    const auto c = fixture.state("c", 8);
    const auto writeA = fixture.write(grh::registerWritePort, a, {en, input, clock});
    const auto writeB = fixture.write(grh::registerWritePort, b, {en, fixture.read(a), clock});
    const auto writeC = fixture.write(grh::registerWritePort, c, {en, fixture.read(b), clock});
    schedule(fixture);
    require(sim::requireNbaSchedule(&fixture.session, fixture.graph).blocks.empty(), "Shift chain needs no NBA");
    for (const auto writer : {writeA, writeB, writeC})
        require(owner(fixture.graph, writer).front() == "compute", "Shift chain state is not in place");
    require(position(fixture, fixture.graph.valueDef(fixture.graph.opOperands(writeB).back())) <= position(fixture, writeA),
            "Shift chain reads a after it is written");
    require(position(fixture, fixture.graph.valueDef(fixture.graph.opOperands(writeC).back())) <= position(fixture, writeB),
            "Shift chain reads b after it is written");
}

void interleavedGates() {
    Fixture fixture;
    const auto aClock = fixture.input("clock");
    const auto bClock = fixture.input("reset");
    const auto enable = fixture.input("enable");
    const auto state = fixture.state("q", 8);
    const auto other = fixture.state("r", 8);
    const auto x = fixture.input("data", 8);
    const auto sum = fixture.compute(grh::add, Fixture::type(8), {fixture.read(other), x});
    const auto a0 = fixture.write(grh::registerWritePort, state, {enable, sum, aClock});
    const auto b = fixture.write(grh::registerWritePort, state, {enable, x, bClock});
    const auto a1 = fixture.write(grh::registerWritePort, state, {enable, fixture.constant(8, "8'h0"), aClock});
    const auto r = fixture.write(grh::registerWritePort, other, {enable, sum, bClock});
    schedule(fixture, "-max-supernode-nodes=2", "-fold-scalar-writes=1");
    const auto& nba = sim::requireNbaSchedule(&fixture.session, fixture.graph);
    require(nba.blocks.size() == 3, "Interleaved gates need three ordered NBA layers");
    const std::array writes{a0, b, a1};
    for (std::size_t i = 0; i < writes.size(); ++i) {
        require(owner(fixture.graph, writes[i]) == Owner{"nba"}, "Writer escaped NBA");
        require(nba.blocks[i].writers == std::vector{writes[i]} && nba.blocks[i].priority == i, "NBA writer order drift");
    }
    const auto sumDef = fixture.graph.valueDef(fixture.graph.opOperands(a0).back());
    require(position(fixture, sumDef) < position(fixture, r), "Shared NBA input must be published before the write");
    require(nba.compute[position(fixture, sumDef)].kind == sim::ComputeKind::Combination, "NBA operand was gated");

    auto restored = Design::fromJsonString(json(fixture.design));
    auto& graph = *restored.findGraph("top");
    SessionStore session;
    const auto before = json(restored);
    require(!sim::findNbaSchedule(&session, graph), "Schedule escaped its session");
    run(restored, "split-compute-nba", session);
    const auto& rebuilt = sim::requireNbaSchedule(&session, graph);
    require(before == json(restored) && rebuilt.blocks.size() == nba.blocks.size(), "NBA replay changed the checkpoint");
    for (std::size_t i = 0; i < nba.blocks.size(); ++i)
        require(rebuilt.blocks[i].priority == nba.blocks[i].priority &&
                rebuilt.blocks[i].edges.size() == nba.blocks[i].edges.size() &&
                rebuilt.blocks[i].writers.size() == nba.blocks[i].writers.size(), "NBA replay changed the blocks");
    graph.setMetadata("test.revision", true);
    rejects([&] { sim::requireNbaSchedule(&session, graph); }, "Stale NBA schedule was reused");

    fixture.graph.setAttr(a1, sim::kPartition, owner(fixture.graph, r));
    require(!sim::verifyGraph(fixture.graph).empty(), "Validator accepted an interleaved state partly in Compute");
}

void exchange(bool absorbReads) {
    Fixture fixture;
    const auto clk = fixture.input("clk");
    const auto otherClk = fixture.input("other");
    const auto en = fixture.input("en");
    const auto a = fixture.state("a", 8);
    const auto b = fixture.state("b", 8);
    const auto ar = fixture.read(a), br = fixture.read(b);
    const auto aw = fixture.write(grh::registerWritePort, a, {en, br, clk});
    const auto bw = fixture.write(grh::registerWritePort, b, {en, ar, otherClk});
    fixture.convert();
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session,
        {"-max-supernode-nodes=2", absorbReads ? "-absorb-state-reads=1" : "-absorb-state-reads=0"});
    run(fixture.design, "split-compute-nba", fixture.session);
    const auto& nba = sim::requireNbaSchedule(&fixture.session, fixture.graph);
    if (!absorbReads) {
        require(nba.blocks.empty(), "A pair of combination reads must not cause an NBA cycle");
        return;
    }
    require(nba.blocks.size() == 1 && nba.blocks.front().writers == std::vector{aw},
            "Read cycle should defer the first declared state only");
    require(position(fixture, fixture.graph.valueDef(fixture.graph.opOperands(aw).back())) < position(fixture, bw),
            "Deferred read must be published before the in-place write");
}

void writerSegments() {
    Fixture fixture;
    const auto clock = fixture.input("clock"), reset = fixture.input("reset");
    const auto enable = fixture.input("enable");
    const auto state = fixture.state("q", 8);
    const auto data = fixture.input("data", 8);
    const auto a = fixture.write(grh::registerWritePort, state, {enable, data, clock});
    const auto a2 = fixture.write(grh::registerWritePort, state, {enable, data, clock});
    const auto b = fixture.write(grh::registerWritePort, state, {enable, data, reset});
    schedule(fixture, "-max-supernode-nodes=1", "-fold-scalar-writes=1");
    const auto& nba = sim::requireNbaSchedule(&fixture.session, fixture.graph);
    require(nba.blocks.empty(), "Contiguous event gates need no NBA");
    const auto writers = fixture.graph.operations();
    for (const auto op : {a, a2, b})
        require(std::ranges::find(writers, op) != writers.end(), "A state with multiple event gates was folded");
    require(position(fixture, a) == position(fixture, a2) && position(fixture, a2) < position(fixture, b),
            "State writers must remain in ordered event gate groups");
    fixture.graph.setAttr(a2, sim::kPartition, owner(fixture.graph, b));
    require(sim::verifyGraph(fixture.graph).find("Multiple event gates") != std::string::npos,
            "Validator accepted a supernode with different event gates");
}

void canonicalEventGates() {
    Fixture fixture;
    const auto clock = fixture.input("clock"), reset = fixture.input("reset");
    const auto enable = fixture.input("enable"), data = fixture.input("data", 8);
    const auto state = fixture.state("q", 8);
    const auto first = fixture.write(grh::registerWritePort, state, {enable, data, clock, reset}, {"posedge", "negedge"});
    const auto second = fixture.write(grh::registerWritePort, state, {enable, data, reset, clock}, {"negedge", "posedge"});
    schedule(fixture, "-max-supernode-nodes=1");
    const auto& nba = sim::requireNbaSchedule(&fixture.session, fixture.graph);
    require(nba.blocks.empty() && position(fixture, first) == position(fixture, second),
            "Reordered equivalent event edges must share a writer supernode");
    require(nba.compute[position(fixture, first)].gate->edges.size() == 2,
            "Canonical event gate omitted a detector");
}

void disjointArrayWriterPriority() {
    Fixture fixture;
    const auto clock = fixture.input("clock"), otherClock = fixture.input("other_clock");
    const auto enable = fixture.input("enable"), index = fixture.input("index");
    const auto zero = fixture.constant(1, "1'b0"), one = fixture.constant(1, "1'b1");
    const auto leaf = fixture.constant(8, "8'd42"), row = fixture.constant(16, "16'd42");
    const auto array = fixture.state("array", 32, {2, 2});
    const auto write = [&](std::initializer_list<wolvrix::lib::core::ValueId> args) {
        return fixture.write(grh::registerWriteArrayPort, array, args);
    };
    const auto firstRow = write({enable, zero, row, clock});
    const auto disjoint = write({enable, one, zero, leaf, clock});
    const auto overlap = write({enable, zero, one, leaf, clock});
    const auto dynamic = write({enable, index, zero, leaf, otherClock});
    const auto laterFirst = write({enable, zero, zero, leaf, clock});
    const auto laterLast = write({enable, one, one, leaf, clock});
    schedule(fixture);
    const auto& blocks = sim::requireNbaSchedule(&fixture.session, fixture.graph).blocks;
    const std::vector<std::vector<OperationId>> expected{
        {firstRow, disjoint}, {overlap}, {dynamic}, {laterFirst, laterLast}};
    require(blocks.size() == expected.size(), "Disjoint array writes did not share NBA priority");
    for (std::size_t i = 0; i < expected.size(); ++i) {
        require(blocks[i].priority == i && blocks[i].writers == expected[i],
                "NBA array priority lost an overlapping or dynamic ordering barrier");
    }
}
} // namespace

int main() {
    try {
        shiftChain();
        interleavedGates();
        exchange(true);
        exchange(false);
        writerSegments();
        canonicalEventGates();
        disjointArrayWriterPriority();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
