#include "transform/memory_init_check.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"

#include <stdexcept>

namespace wolvrix::lib::transform
{

    MemoryInitCheckPass::MemoryInitCheckPass()
        : core::Pass("memory-init-check", "memory-init-check",
               "Validate array register initialization", detail::validateRtlInput)
    {
    }

    core::PassResult MemoryInitCheckPass::run()
    {
        core::PassResult result;
        for (const auto* graph : graphs())
        {
            for (const auto op : graph->operations())
            {
                if (graph->opKind(op) != ::wolvrix::lib::dialect::grh::op::registerDecl || !graph->opAttrRange(op).find("shape"))
                    continue;

                try
                {
                    ::wolvrix::lib::dialect::grh::explicitStateInitSpec(*graph, op);
                }
                catch (const std::invalid_argument& failure)
                {
                    error(*graph, graph->getOperation(op), failure.what());
                    result.failed = true;
                }
            }
        }
        return result;
    }

} // namespace wolvrix::lib::transform
