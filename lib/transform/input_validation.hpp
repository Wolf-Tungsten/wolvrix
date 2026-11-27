#ifndef WOLVRIX_TRANSFORM_INPUT_VALIDATION_HPP
#define WOLVRIX_TRANSFORM_INPUT_VALIDATION_HPP

#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/grhsim/validation.hpp"

namespace wolvrix::lib::transform::detail {

template <typename SupportsOp>
std::string unsupportedOperation(const core::Graph& graph, SupportsOp supports)
{
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if (!supports(kind))
            return "Cannot process " + std::string(core::toString(kind)) + " (" +
                graph.operationDisplayName(operation) + ")";
    }
    return {};
}

inline std::string rtlOperationProblem(const core::Graph& graph, core::OperationId operation)
{
    const auto kind = graph.opKind(operation);
    const auto* definition = core::findOpDefinition(kind);
    if (!definition || definition->dialect != "grh")
        return "Cannot process " + std::string(core::toString(kind)) + " (" +
            graph.operationDisplayName(operation) + ")";
    if (graph.opAttrRange(operation).find(grhsim::kPartition))
        return "requires unpartitioned GRH input";
    return {};
}

inline std::string rtlGraphProblem(const core::Graph& graph)
{
    if (graph.metadata("grhsim.logicDomain"))
        return "requires GRH input before dialect translation";
    return {};
}

inline std::string validateRtlInput(const core::Graph& graph)
{
    if (auto problem = rtlGraphProblem(graph); !problem.empty()) return problem;
    for (const auto operation : graph.operations()) {
        if (auto problem = rtlOperationProblem(graph, operation); !problem.empty()) return problem;
    }
    return {};
}

inline std::string validateRtlInputWithoutSemanticPartitions(const core::Graph& graph)
{
    if (graph.semanticTree())
        return "SemanticTree Node membership is not supported";
    if (auto problem = rtlGraphProblem(graph); !problem.empty()) return problem;
    for (const auto operation : graph.operations()) {
        if (graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate)
            return "Cannot process grh.combArrayUpdate (" + graph.operationDisplayName(operation) + ")";
        if (auto problem = rtlOperationProblem(graph, operation); !problem.empty()) return problem;
    }
    return {};
}

} // namespace wolvrix::lib::transform::detail

#endif
