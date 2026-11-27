#include "grhsim_partition_fixture.hpp"
#include "transform/grhsim/commit-schedule.hpp"

namespace {
using namespace partition_test;
using wolvrix::lib::core::OperationId;
using wolvrix::lib::core::OperationIdHash;
namespace grh = wolvrix::lib::dialect::grh::op;

void globallyOrderedBlocks()
{
    Fixture fixture;
    const auto clk = fixture.input("clk");
    const auto rst = fixture.input("rst");
    const auto enable = fixture.input("enable");
    const auto data = fixture.input("data", 8);
    const auto indexInput = fixture.input("index", 2);
    const auto sum = fixture.compute(grh::add, Fixture::type(8), {data, data});
    const auto index = fixture.compute(grh::add, Fixture::type(2),
                                       {indexInput, fixture.constant(2, "2'd1")});
    const auto arrayEnable = fixture.compute(grh::eq, Fixture::type(1),
                                             {data, fixture.constant(8, "8'd0")});
    const auto a = fixture.state("a", 8);
    const auto b = fixture.state("b", 8);
    const auto c = fixture.state("c", 32, {4});
    const auto a1 = fixture.write(grh::registerWritePort, a, {enable, data, clk});
    const auto b0 = fixture.write(grh::registerWritePort, b, {enable, data, rst, clk}, {"negedge", "posedge"});
    const auto a0 = fixture.write(grh::registerWritePort, a, {enable, sum, clk, rst}, {"posedge", "negedge"});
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
    run(fixture.design, "split-compute-commit", fixture.session);
    for (const auto op : fixture.graph.operations())
        require((owner(fixture.graph, op) == Owner{"commit"}) == writers.contains(op),
                "Commit owner does not match the design-state write set");
    for (const auto source : {sum, index, arrayEnable, read})
        require(owner(fixture.graph, fixture.graph.valueDef(source)) == Owner{"compute"},
                "Exclusive writer operand escaped Compute");
    run(fixture.design, "partition-compute", fixture.session);
    run(fixture.design, "partition-commit", fixture.session);
    const auto& schedule = sim::requireCommitSchedule(&fixture.session, fixture.graph);
    require(schedule.blocks.size() == 3, "Expected two level-zero blocks and one level-one block");
    const auto& blocks = schedule.blocks;
    decltype(writers) scheduled;
    for (const auto& block : blocks)
        for (const auto writer : block.writers)
            require(scheduled.insert(writer).second, "Commit scheduled a write more than once");
    require(scheduled == writers, "Commit blocks do not exactly cover the design-state write set");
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
    run(fixture.design, "partition-commit", freshSession);
    require(originalStamp.matches(fixture.graph), "Rebuilding schedule mutated the graph");
    fixture.graph.setMetadata("test.revision", true);
    rejects([&] { sim::requireCommitSchedule(&freshSession, fixture.graph); },
            "Commit schedule was reused after a graph revision");
}
} // namespace

int main()
{
    try {
        globallyOrderedBlocks();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
