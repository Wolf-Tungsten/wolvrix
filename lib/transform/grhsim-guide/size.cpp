#include "transform/grhsim-guide/size.hpp"

#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-emit/shape.hpp"

#include <algorithm>

namespace wolvrix::lib::transform::guide {

namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

std::size_t emissionSizeWidth(const core::Graph& graph, core::OperationId operation)
{
    const auto kind = graph.opKind(operation);
    auto operands = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    int32_t width = 0;
    if (sim::isWriter(kind)) {
        const auto data = sim::writerDataOperandIndex(kind, operands.size());
        const auto firstData = kind == sim::op::latchWritePort ? 1u : 2u;
        const bool indexed = kind == sim::op::registerWriteArrayPort || kind == sim::op::registerWriteArrayMaskPort;
        if (!data || *data != firstData + indexed || kind == sim::op::registerFillPort)
            return 0;
        const auto state = grh::stateLogicalType(graph, sim::writerTarget(graph, operation));
        if (state.kind != core::ValueType::Logic || state.shape.size() != indexed || state.leafWidth() > 64)
            return 0;
        width = state.leafWidth();
    } else {
        if (results.size() != 1 || (kind == grh::op::concat && operands.size() != 2))
            return 0;
        if (kind == grh::op::sliceArray || kind == grh::op::registerReadArrayPort) {
            core::LogicalType array;
            if (kind == grh::op::sliceArray && operands.size() == 2) {
                array = graph.valueLogicalType(operands.front());
                operands = operands.subspan(1);
            } else if (kind == grh::op::registerReadArrayPort && operands.size() == 1) {
                const auto state = partition::stateDeclaration(graph, operation);
                if (state) array = grh::stateLogicalType(graph, state);
            }
            if (array.kind != core::ValueType::Logic || array.shape.size() != 1 ||
                graph.valueWidth(results.front()) != array.leafWidth())
                return 0;
        }
    }

    for (const auto values : {operands, results}) {
        for (const auto value : values) {
            if (graph.valueType(value) != core::ValueType::Logic || !graph.valueShape(value).empty())
                return 0;
            width = std::max(width, graph.valueWidth(value));
        }
    }
    return static_cast<std::size_t>(width);
}

std::optional<std::size_t> estimateEmissionSize(core::OperationKind kind, std::size_t width) noexcept
{
    // Count the operators in the canonical lowering's body (including its
    // plain result store), before storage, masks/casts used for normalization,
    // scope guards and cross-node publication are chosen. Count loop syntax
    // once and use the larger canonical branch when the key lacks a detail.
    if (width == 0 || width > static_cast<std::size_t>(emit::nativeWidthLimit))
        return std::nullopt;

    constexpr std::size_t store = 1;
    using namespace dialect::grh::op;
    switch (kind) {
    // E-10: Lowering::pure, Lowering::publish, literal.
    case constant: {
        if (width <= 64) return store;
        const auto words = (width + 63) / 64;
        return store + words + (words - 1); // Every limb shifted, then ORed together.
    }
    case assign:
        return store;
    case add:
    case sub:
    case mul:
    case eq:
    case ne:
    case caseEq:
    case caseNe:
    case wildcardEq:
    case wildcardNe:
    case lt:
    case le:
    case gt:
    case ge:
    case bitAnd:
    case bitOr:
    case bitXor:
    case bitNot:
    case logicNot:
    case reduceAnd:
    case reduceNand:
    case reduceOr:
        return store + 1;
    case bitXnor:
    case reduceNor:
        return store + 1 + 1;
    case div:
    case mod:
        return store + 1 + 1 + 1; // Quotient/remainder, zero test, select.
    case logicAnd:
    case logicOr:
        return store + 2 + 1; // Two nonzero tests and short circuit.
    case reduceXor:
    case reduceXnor:
        // Temporary + for(init / comparison / multiply) + XOR/shift + low bit.
        return store + 1 + 3 + 2 + 1 + (kind == reduceXnor);

    // E-11: Lowering::pure and Lowering::assembly.
    case sliceStatic:
        return store + 1; // The overlapping scalar slice shifts once.
    case shl:
    case lShr:
    case sliceDynamic:
        return store + 1 + 1 + 1; // Shift, range test, and select.
    case aShr:
        return store + 1 + 1 + 1 + 2; // Also select the signed overflow fill.
    case sim::op::ctz: case sim::op::clz: return store + 3;
    case sim::op::popcount: return store + 1;
    case sim::op::bitpack: return store + 2 * width - 2;
    case sim::op::oneHotMux: return store + 4 * width;
    case concat:
        // Accumulator init, then two shift/ORs (flat) or one shift/OR,
        // one pair declaration and one assignment (pair tree).
        return store + 1 + 4;
    case replicate:
        return store + 1 + 3 + 3; // Temporary, for control, multiply/shift/OR.

    // E-12 and E-13: Lowering::pure, before local rewrites and caching.
    case mux:
        return store + 1 + 1; // Nonzero test and select.
    case registerReadPort:
    case latchReadPort:
        return store; // Read the scalar member directly.
    case sliceArray:
    case registerReadArrayPort:
        return store + 1 + 2; // Subscript, optional range test and select.

    // E-14: Lowering::make, with the posedge/negedge pulse expression.
    case sim::op::edgeDetect:
        return store + 2 + 2 + 1; // Sample/test, detect, and update history.

    // E-18: Lowering::write. Count the unshared Compute write's enable
    // test, next-value binding, change comparison and store. The indexed
    // variant adds range test/conjunction, offset multiply/add, subscript
    // and cell binding. A mask adds nonzero test/conjunction and four bit ops.
    case sim::op::registerWritePort:
        return store + 3;
    case sim::op::registerWriteMaskPort:
    case sim::op::latchWritePort:
        return store + 3 + 6;
    case sim::op::registerWriteArrayPort:
        return store + 3 + 6;
    case sim::op::registerWriteArrayMaskPort:
        return store + 3 + 6 + 6;
    default:
        return std::nullopt;
    }
}

} // namespace wolvrix::lib::transform::guide
