#include "transform/verify.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grh/builders.hpp"
#include "ingest/node_attributes.hpp"

#include <cstdint>
#include <exception>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace wolvrix::lib::transform
{

    namespace
    {
        using wolvrix::lib::core::Graph;
        using wolvrix::lib::core::InoutPort;
        using wolvrix::lib::core::OperationId;
        using wolvrix::lib::core::Port;
        using wolvrix::lib::core::ValueId;
    } // namespace

    GrhVerifyPass::GrhVerifyPass()
        : core::Pass("grh.verify", "grh.verify", "Structural verifier for GRH graphs")
    {
    }

    core::PassResult GrhVerifyPass::run()
    {
        core::PassResult result;
        for (Graph* graph : graphs(true))
        {
            if (!graph)
            {
                continue;
            }

            for (const std::string &entry : graph->validateDeclaredSymbols())
            {
                error(*graph, "grh.verify: " + entry);
            }

            try
            {
                if (const std::string problem = graph->validateUseLists(); !problem.empty())
                    error(*graph, "grh.verify: " + problem);
                for (const auto& problem : graph->validateSemanticTree())
                    error(*graph, "grh.verify: " + problem);
                for (const auto& problem : ingest::node::scanAttributeErrors(*graph))
                    error(*graph, "grh.verify: " + problem);
            }
            catch (const std::exception& exception)
            {
                error(*graph, "grh.verify: " + std::string(exception.what()));
            }

            for (const ValueId valueId : graph->values())
            {
                try { graph->valueLogicalType(valueId).validate(); }
                catch (const std::exception& exception)
                {
                    error(*graph, graph->getValue(valueId), "grh.verify: " + std::string(exception.what()));
                }
            }

            for (const Port &port : graph->inputPorts())
            {
                if (!graph->valueIsInput(port.value))
                {
                    error(*graph, "grh.verify: input port " + port.name +
                                      " binds a value without the isInput flag");
                }
            }
            for (const Port &port : graph->outputPorts())
            {
                if (!graph->valueIsOutput(port.value))
                {
                    error(*graph, "grh.verify: output port " + port.name +
                                      " binds a value without the isOutput flag");
                }
            }
            for (const InoutPort &port : graph->inoutPorts())
            {
                for (const ValueId member : {port.in, port.out, port.oe})
                {
                    if (!graph->valueIsInout(member))
                    {
                        error(*graph, "grh.verify: inout port " + port.name +
                                          " binds a value without the isInout flag");
                    }
                }
            }

            std::unordered_map<std::string, std::unordered_set<int64_t>> usedWriterOrders;
            for (const OperationId opId : graph->operations())
            {
                const auto reportError = [&](const std::string& problem) {
                    error(*graph, graph->getOperation(opId), "grh.verify: " + problem);
                };
                if (const auto problem = core::verifyOpDefinition(*graph, opId); !problem.empty())
                {
                    reportError(problem);
                    continue;
                }

                const auto kind = graph->opKind(opId);
                const auto* definition = core::findOpDefinition(kind);
                try
                {
                    const auto problem = definition->verifyInGraph(design(), *graph, opId, [&](std::string message) {
                        warning(*graph, graph->getOperation(opId), "grh.verify: " + std::move(message));
                    });
                    if (!problem.empty())
                    {
                        reportError(problem);
                        continue;
                    }

                    // GRH writers targeting the same state must have distinct priorities.
                    const bool latchWriter = kind == ::wolvrix::lib::dialect::grh::op::latchWritePort;
                    if (latchWriter || ::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind))
                    {
                        const auto symbol = core::readAttribute<std::string>(
                            *graph, opId, latchWriter ? "latchSymbol" : "regSymbol").value();
                        const auto order = core::readAttribute<int64_t>(*graph, opId, "writerOrder").value();
                        if (!usedWriterOrders[symbol].insert(order).second)
                            reportError("duplicate writerOrder for state '" + symbol + "'");
                    }
                }
                catch (const std::exception& exception)
                {
                    reportError(std::string(definition->name) + ": " + exception.what());
                }
            }
        }

        result.failed = diags().hasError();
        return result;
    }

} // namespace wolvrix::lib::transform
