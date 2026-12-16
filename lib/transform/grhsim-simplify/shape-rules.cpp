#include "shape-rules.hpp"

#include "core/attributes.hpp"
#include "dialect/grh/ops.hpp"

namespace wolvrix::lib::transform::simplify {
using namespace core;
namespace grh = dialect::grh;

void appendReadIndexes(const Graph& graph, OperationId op, std::span<const std::string> indexes,
                       std::vector<ReadIndex>& result) {
    const auto constants = readAttribute<std::vector<int64_t>>(graph, op, readConstantIndicesAttr);
    const auto bounds = readAttribute<std::vector<int64_t>>(graph, op, readInBoundsAttr);
    const auto operands = graph.opOperands(op);
    const bool stateRead = graph.opKind(op) == grh::op::registerReadArrayPort;
    for (std::size_t i = 0; i < indexes.size(); ++i) {
        const auto signedWidth = stateRead && graph.valueSigned(operands[i])
            ? graph.valueWidth(operands[i]) : 0;
        result.push_back({indexes[i], constants && i < constants->size() ? (*constants)[i] : -1,
                          bounds && i < bounds->size() && (*bounds)[i] == 1, signedWidth});
    }
}

} // namespace wolvrix::lib::transform::simplify
