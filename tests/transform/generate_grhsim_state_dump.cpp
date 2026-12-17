#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/grhsim-emit/writer.hpp"
#include "transform/grhsim-partition/shape.hpp"
#include "transform/grhsim-partition/skeleton.hpp"

#include <stdexcept>

int main(int argc, char** argv)
{
    using namespace wolvrix::lib;
    using namespace core;
    namespace grh = dialect::grh;
    namespace partition = transform::partition;
    if (argc != 2) return 1;
    Design design;
    auto& graph = design.createGraph("dump");
    design.markAsTop("dump");
    partition::Schedule schedule;
    schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    const auto state = [&](std::string_view name, LogicalType type, std::string value) {
        const auto op = graph.createOperation(grh::op::registerDecl, graph.internSymbol(name));
        grh::setStateLogicalType(graph, op, type);
        grh::setStateInitSpec(graph, op, {{grh::InitKind::Constant, std::move(value)}});
        schedule.states.push_back({op});
    };
    constexpr auto logic = ValueType::Logic;
    constexpr auto two = LogicDomain::TwoState;
    state("first", {logic, 5, true, two}, "5'h1f");
    state("matrix", {logic, 12, false, two, {2, 2}}, "12'ha53");
    state("price", {ValueType::Real}, "-3.125");
    state("message", {ValueType::String}, "quoted \"value\"");
    state("second", {logic, 8, false, two}, "8'h83");
    state("empty", {logic, 12, false, two, {4}}, "'0");
#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 128
    state("wide", {logic, 65, false, two}, "65'h10000000000000001");
    state("wide_pair", {logic, 130, true, two, {2}}, "130'h200000000000000000000000000000003");
#endif
#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 131073
    state("large", {logic, 131073, false, two}, "131073'habc");
#endif
    partition::SkeletonOptions options;
    options.maxFunctionOps = 2;
    options.maxTuFunctions = 256;
    auto shape = partition::planShape(design, graph, schedule, 1, options.maxFunctionOps);
    // Dirty both four-element arrays so a second init must clear the zero-initialized one.
    shape.afterOutput.push_back({{}, "for (auto& row : grh_state_1) row.fill(7);\n"});
    const auto model = partition::planSkeleton(graph, schedule, std::move(shape), options, 1);
    if (model.functionGroups.size() != 1 || !model.tableGroups.empty())
        throw std::runtime_error("Unexpected dump fixture translation units");
    transform::emit::writeModel(model, argv[1], 1);
}
