#include "grhsim_partition_fixture.hpp"
#include "transform/grhsim/commit-schedule.hpp"

namespace {
using namespace partition_test;
using wolvrix::lib::core::OperationId;
using wolvrix::lib::core::OperationIdHash;
using wolvrix::lib::core::ValueId;
namespace grh = wolvrix::lib::dialect::grh::op;

void globallyOrderedBlocks()
{
    Fixture fixture;
    const auto clk = fixture.input("clk");
    const auto rst = fixture.input("rst");
    const auto enable = fixture.input("enable");
    const auto data = fixture.input("data", 8);
    const auto datum = fixture.constant(8, "8'd42");
    const auto indexInput = fixture.input("index", 2);
    const auto sum = fixture.compute(grh::add, Fixture::type(8), {data, data});
    const auto index = fixture.compute(grh::add, Fixture::type(2),
                                       {indexInput, fixture.constant(2, "2'd1")});
    const auto arrayEnable = fixture.compute(grh::eq, Fixture::type(1),
                                             {data, fixture.constant(8, "8'd0")});
    const auto a = fixture.state("a", 8);
    const auto b = fixture.state("b", 8);
    const auto c = fixture.state("c", 32, {4});
    const auto a1 = fixture.write(grh::registerWritePort, a, {enable, datum, clk});
    const auto b0 = fixture.write(grh::registerWritePort, b, {arrayEnable, sum, rst, clk}, {"negedge", "posedge"});
    const auto a0 = fixture.write(grh::registerWritePort, a, {arrayEnable, sum, clk, rst}, {"posedge", "negedge"});
    const auto c0 = fixture.write(grh::registerWriteArrayPort, c, {arrayEnable, index, fixture.read(a), clk});
    fixture.graph.setAttr(a0, "writerOrder", int64_t{7});
    fixture.graph.setAttr(a1, "writerOrder", int64_t{11});

    fixture.convert();
    run(fixture.design, "split-event-output", fixture.session);
    const auto operations = fixture.graph.operations();
    std::unordered_set<OperationId, OperationIdHash> writers;
    for (const auto op : operations) {
        if (wolvrix::lib::dialect::grhsim::isWriter(fixture.graph.opKind(op))) {
            require(owner(fixture.graph, op) == Owner{"compute"}, "Writer escaped the unpartitioned Compute graph");
            writers.insert(op);
        }
    }
    require(writers == decltype(writers){a0, a1, b0, c0}, "Conversion lost a design-state write");
    const auto read = fixture.graph.opOperands(c0).back();
    run(fixture.design, "activity-partition", fixture.session, {"-max-supernode-nodes=1"});
    const auto aOwner = owner(fixture.graph, a0);
    require(aOwner.size() == 3 && aOwner.front() == "compute" && owner(fixture.graph, a1) == aOwner,
            "Writers to the same state must share one Activity node at capacity one");
    require(owner(fixture.graph, fixture.graph.valueDef(sum))[1] != aOwner[1],
            "The test requires a cross-partition operand with only a Commit consumer");
    const auto order = fixture.graph.metadata(sim::kComputePartitionOrder);
    const auto dataEdges = fixture.graph.metadata(sim::kActivityDataEdges);
    const auto dependencyEdges = fixture.graph.metadata(sim::kActivityDependencyEdges);
    require(dataEdges && !std::get<std::vector<int64_t>>(*dataEdges).empty(), "No Activity data edges recorded");
    run(fixture.design, "split-compute-commit", fixture.session);
    for (const auto writer : writers)
        require(owner(fixture.graph, writer).front() == "commit", "Design state writer escaped Commit");
    require(owner(fixture.graph, a0) == Owner{"commit", aOwner[1], aOwner[2]} &&
                owner(fixture.graph, a1) == owner(fixture.graph, a0),
            "Commit split lost the writers' shared Activity node");
    require(fixture.graph.metadata(sim::kComputePartitionOrder) == order &&
                fixture.graph.metadata(sim::kActivityDataEdges) == dataEdges &&
                fixture.graph.metadata(sim::kActivityDependencyEdges) == dependencyEdges,
            "Commit split changed the frozen Activity graph");
    const auto clone = fixture.graph.opOperands(a1).back();
    require(clone != datum && owner(fixture.graph, fixture.graph.valueDef(clone)) == owner(fixture.graph, a1),
            "Commit constant was not cloned into the writer owner's leaf");
    for (const auto source : {sum, index, arrayEnable, read})
        require(owner(fixture.graph, fixture.graph.valueDef(source)).front() == "compute",
                "Exclusive writer operand escaped Compute");
    const auto& schedule = sim::requireCommitSchedule(&fixture.session, fixture.graph);
    require(schedule.blocks.size() == 3, "Expected two level-zero blocks and one level-one block");
    const auto& blocks = schedule.blocks;
    decltype(writers) scheduled;
    for (const auto& block : blocks)
        for (const auto writer : block.writers)
            require(scheduled.insert(writer).second, "Commit scheduled a write more than once");
    require(scheduled == writers, "Commit blocks do not exactly cover the design-state write set");
    for (const auto& block : blocks) {
        decltype(writers) shadowWriters;
        for (const auto& shadow : block.shadows)
            for (const auto writer : shadow.writers)
                require(owner(fixture.graph, writer)[1] == shadow.computeOwner && shadowWriters.insert(writer).second,
                        "Shadow membership differs from the Activity partition");
        require(shadowWriters == decltype(writers)(block.writers.begin(), block.writers.end()),
                "Shadow partitions do not cover their block");
    }
    const auto sameEdgeSet = std::find_if(blocks.begin(), blocks.end(), [](const auto& block) {
        return block.edges.size() == 2;
    });
    require(sameEdgeSet != blocks.end() && sameEdgeSet->priority == 0 &&
                sameEdgeSet->writers == std::vector{b0, a0},
            "Reordered equivalent edge lists did not cluster across states");
    require(blocks[0].priority == 0 && blocks[1].priority == 0 &&
                blocks[2].priority == 1 && blocks[2].writers == std::vector{a1},
            "Commit did not complete all priority-zero blocks first");

    wolvrix::lib::core::SessionStore freshSession;
    rejects([&] { sim::requireCommitSchedule(&freshSession, fixture.graph); },
            "Commit schedule resolved IDs leaked across sessions");
    const auto originalStamp = wolvrix::lib::core::DesignStamp::capture(fixture.graph);
    run(fixture.design, "split-compute-commit", freshSession);
    require(originalStamp.matches(fixture.graph), "Rebuilding schedule mutated the graph");
    fixture.graph.setMetadata("test.revision", true);
    rejects([&] { sim::requireCommitSchedule(&freshSession, fixture.graph); },
            "Commit schedule was reused after a graph revision");
    fixture.graph.setAttr(a1, sim::kPartition, Owner{"commit", aOwner[1], "foreign_node"});
    require(sim::verifyGraph(fixture.graph) == "Writers to one state must share an Activity node",
            "Schedule replay accepted writers detached from their shared Activity node");
}

void disjointStaticWriterPriority()
{
    Fixture fixture;
    const auto clock = fixture.input("clock");
    const auto enable = fixture.input("enable");
    const auto index = fixture.input("index");
    const auto zero = fixture.constant(1, "1'b0");
    const auto one = fixture.constant(1, "1'b1");
    const auto leaf = fixture.constant(8, "8'd42");
    const auto row = fixture.constant(16, "16'd42");
    const auto array = fixture.state("array", 32, {2, 2});
    const auto write = [&](std::initializer_list<ValueId> args) {
        return fixture.write(grh::registerWriteArrayPort, array, args);
    };
    const auto firstRow = write({enable, zero, row, clock});
    const auto disjoint = write({enable, one, zero, leaf, clock});
    const auto overlap = write({enable, zero, one, leaf, clock});
    const auto dynamic = write({enable, index, zero, leaf, clock});
    const auto laterFirst = write({enable, zero, zero, leaf, clock});
    const auto laterLast = write({enable, one, one, leaf, clock});
    fixture.convert();
    fixture.split();
    fixture.partition();

    const auto& blocks = sim::requireCommitSchedule(&fixture.session, fixture.graph).blocks;
    const std::vector<std::vector<OperationId>> expected{
        {firstRow, disjoint}, {overlap}, {dynamic}, {laterFirst, laterLast}};
    require(blocks.size() == expected.size(), "Disjoint array writes did not share priority");
    for (std::size_t i = 0; i < expected.size(); ++i)
        require(blocks[i].priority == i && blocks[i].writers == expected[i] &&
                    blocks[i].shadows.size() == 1 && blocks[i].shadows.front().writers == expected[i],
                "Array shadow priority lost an overlapping or dynamic ordering barrier");
}
} // namespace

int main()
{
    try {
        globallyOrderedBlocks();
        disjointStaticWriterPriority();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
