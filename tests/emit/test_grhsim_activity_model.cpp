#include "emit/grhsim_activity_model.hpp"

#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <array>
#include <iostream>
#include <stdexcept>

namespace {

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::emit;
namespace grh = wolvrix::lib::dialect::grh;
namespace op = grh::op;

void check(bool condition, const char *message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename Action>
void rejects(Action action, const char *message)
{
    try {
        action();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error(message);
}

void testActivity()
{
    Design design;
    Graph &graph = design.createGraph("top");
    const auto low = graph.createValue(8, false);
    const auto high = graph.createValue(8, false);
    const auto clock = graph.createValue(1, false);
    const auto index = graph.createValue(1, false);
    graph.bindInputPort("low", low);
    graph.bindInputPort("high", high);
    graph.bindInputPort("clock", clock);
    graph.bindInputPort("index", index);

    const std::array lanes{low, high};
    const auto array = grh::createArray(graph, lanes);
    const auto decl = graph.createOperation(op::registerDecl, graph.internSymbol("state"));
    grh::setStateLogicalType(graph, decl, graph.valueLogicalType(array));
    const auto read = graph.createOperation(op::registerReadArrayPort);
    const auto readData = graph.createValue(8, false);
    graph.addOperand(read, index);
    graph.setAttr(read, "regSymbol", std::string("state"));
    graph.addResult(read, readData);

    const auto write = graph.createOperation(op::registerWriteArrayMaskPort);
    const auto enable = graph.createValue(1, false);
    const auto one = graph.createOperation(op::constant);
    graph.addResult(one, enable);
    graph.setAttr(one, "constValue", std::string("1'b1"));
    for (auto operand : {enable, index, low, high, clock}) {
        graph.addOperand(write, operand);
    }
    graph.setAttr(write, "regSymbol", std::string("state"));
    graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
    graph.setAttr(write, "writerOrder", int64_t{0});

    GrhSimExecutionPlan plan;
    plan.graph = graph.id();
    plan.graphName = "top";
    using Phase = GrhSimExecutionPlan::Phase;
    plan.groups.push_back({0, 0, Phase::Compute, 0, {read}});
    plan.groups.push_back({1, 1, Phase::Commit, 0, {write}});
    plan.inputs = {{low, {}, false, {}}, {high, {}, false, {}},
                   {clock, {}, false, {}}, {index, {}, false, {}}};
    plan.events.push_back({write, {clock}, {"posedge"}});
    plan.states.push_back({"state", {0}, true});
    plan.writes.push_back({write, "state", false, true, enable, high, 8});

    GrhSimActivitySeeds seeds;
    seeds.inputs = {{low, {{0, 8, 1}}}, {high, {{0, 8, 2}}}, {clock, {}}, {index, {}}};
    seeds.events.emplace(clock, GrhSimEventActivity{4, 8, 0});
    const auto activity = analyzeGrhSimActivity(graph, plan, seeds, GrhSimActivityOptions{});
    check(activity.values[array.index] == GrhSimActivityRanges{{0, 8, 1}, {8, 16, 2}},
          "arrayCreate did not preserve low-to-high element ranges");
    check(activity.eventMasks[write.index] == 4 && activity.writeMasks[write.index] == 4,
          "masked array write did not follow its posedge event");
    check(activity.stateMasks.at("state") == 4 && activity.computeGroupMasks.at(0) == 4 &&
          grhsimActivityInRange(activity.values[readData.index], 0, 8) == 4,
          "shaped register did not activate its read after a write");

    plan.writes.front().maskNonzeroProof = GrhSimExecutionPlan::Predicate::False;
    const auto disabled = analyzeGrhSimActivity(graph, plan, seeds, GrhSimActivityOptions{});
    check(disabled.eventMasks[write.index] == 4 && disabled.writeMasks[write.index] == 0 &&
          disabled.provedDisabledWrites == 1 && disabled.values[readData.index].empty(),
          "proved zero mask did not suppress state activation");

    auto bad = plan;
    Graph &other = design.createGraph("other");
    bad.events.front().values.front() = other.createValue(1, false);
    rejects([&] { analyzeGrhSimActivity(graph, bad, seeds); }, "foreign event value was accepted");
    bad = plan;
    ++bad.writes.front().operation.generation;
    rejects([&] { analyzeGrhSimActivity(graph, bad, seeds); }, "stale write ID was accepted");
    bad = plan;
    bad.boundaries.push_back({ValueId::invalid(), {0}, false, {}});
    rejects([&] { analyzeGrhSimActivity(graph, bad, seeds); }, "invalid boundary value was accepted");
    bad = plan;
    bad.activationOverlays = true;
    rejects([&] { analyzeGrhSimActivity(graph, bad, seeds); }, "unsupported dispatch was accepted");
}

} // namespace

int main()
{
    try {
        testActivity();
    } catch (const std::exception &error) {
        std::cerr << "emit-grhsim-activity-model: " << error.what() << '\n';
        return 1;
    }
}
