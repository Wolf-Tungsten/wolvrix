#ifndef WOLVRIX_EMIT_GRHSIM_STATE_LAYOUT_HPP
#define WOLVRIX_EMIT_GRHSIM_STATE_LAYOUT_HPP

#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace wolvrix::lib::emit::detail {

// The emitter stores a scalar inline and an array as contiguous leaf rows.
// A wide leaf uses the same caller-owned word storage as a wide scalar.
struct StateLayout {
    core::OperationId declaration;
    std::string_view symbol;
    core::OperationKind kind;
    core::LogicalType type;
    dialect::grh::InitSpec init;
    std::size_t rowCount;
    int32_t rowWidth;
    // Number of leaf rows skipped by incrementing each index by one.
    std::vector<std::size_t> rowStrides;

    bool isArray() const noexcept { return !type.shape.empty(); }
    bool isLatch() const noexcept { return kind == dialect::grh::op::latch; }

    std::size_t prefixRows(std::size_t indexCount) const
    {
        if (indexCount > rowStrides.size()) {
            throw std::invalid_argument("State index count exceeds the array rank");
        }
        return indexCount == 0 ? rowCount : rowStrides[indexCount - 1];
    }

    // Coordinates have been evaluated by the caller. The backend chooses
    // the index policy before linearization (including legacy power-of-two
    // wrapping). This function checks mathematical array bounds.
    std::optional<std::size_t> firstRow(std::span<const uint64_t> indices) const noexcept
    {
        if (indices.size() > rowStrides.size()) {
            return std::nullopt;
        }
        std::size_t row = 0;
        for (std::size_t axis = 0; axis < indices.size(); ++axis) {
            if (indices[axis] >= static_cast<uint64_t>(type.shape[axis])) {
                return std::nullopt;
            }
            row += static_cast<std::size_t>(indices[axis]) * rowStrides[axis];
        }
        return row;
    }
};

// Declarations own their normalized type and ordered initialization steps.
// The symbol and the operand/attribute views in ports borrow the graph, which
// must remain alive and unchanged while the emitter uses them.
inline StateLayout readStateLayout(const core::Graph &graph, core::OperationId declaration)
{
    namespace grh = dialect::grh;
    const auto kind = graph.opKind(declaration);
    const auto symbol = graph.symbolText(graph.operationSymbol(declaration));
    if ((kind != grh::op::registerDecl && kind != grh::op::latch) || symbol.empty()) {
        throw std::invalid_argument("A state layout requires a named GRH state declaration");
    }

    StateLayout layout{declaration, symbol, kind, grh::stateLogicalType(graph, declaration),
                       grh::stateInitSpec(graph, declaration), 0, 0, {}};
    layout.rowWidth = layout.type.leafWidth();
    layout.rowCount = static_cast<std::size_t>(layout.type.width / layout.rowWidth);
    layout.rowStrides.resize(layout.type.shape.size());
    std::size_t stride = 1;
    for (std::size_t axis = layout.type.shape.size(); axis > 0; --axis) {
        layout.rowStrides[axis - 1] = stride;
        stride *= static_cast<std::size_t>(layout.type.shape[axis - 1]);
    }
    return layout;
}

struct StateReadPort {
    core::OperationId operation;
    core::ValueId result;
    std::span<const core::ValueId> indices;
    std::size_t rowCount;
};

struct StateWritePort {
    core::OperationId operation;
    core::ValueId enable;
    core::ValueId data;
    core::ValueId mask;
    std::span<const core::ValueId> indices;
    std::span<const core::ValueId> events;
    core::StringListView eventEdges;
    // This key is ordered among all writers of the same declaration, even
    // across events and commit groups. Apply sampled writes in ascending order.
    int64_t writerOrder;
    std::size_t rowCount;
    // Data and mask bit zero correspond to bit zero of the first selected row.
    // A broadcast uses the same leaf-width data for every row.
    bool broadcast;
};

[[noreturn]] inline void invalidStatePort(const core::Graph &graph, core::OperationId port,
                                         std::string_view message)
{
    throw std::invalid_argument(graph.operationDisplayName(port) + ": " + std::string(message));
}

inline std::string_view statePortTarget(const core::Graph &graph, core::OperationId port)
{
    namespace grh = dialect::grh;
    const auto kind = graph.opKind(port);
    const bool latch = kind == grh::op::latchReadPort || kind == grh::op::latchWritePort;
    if (!latch && !grh::isRegisterReadPortKind(kind) && !grh::isRegisterWritePortKind(kind)) {
        invalidStatePort(graph, port, "expected a GRH state port");
    }
    const auto attr = graph.opAttrRange(port).find(latch ? "latchSymbol" : "regSymbol");
    const auto symbol = attr ? attr->value().get<std::string>() : std::nullopt;
    if (!symbol || symbol->empty()) {
        invalidStatePort(graph, port, latch ? "missing latchSymbol" : "missing regSymbol");
    }
    return *symbol;
}

inline void verifyStatePortTarget(const core::Graph &graph, core::OperationId port,
                                  const StateLayout &state, bool latch)
{
    if (state.declaration.graph != graph.id() || state.isLatch() != latch ||
        statePortTarget(graph, port) != state.symbol) {
        invalidStatePort(graph, port, "port target does not match the supplied state declaration");
    }
}

inline void verifyStateIndices(const core::Graph &graph, core::OperationId port,
                               std::span<const core::ValueId> indices)
{
    for (const auto index : indices) {
        // The verifier permits shaped index values as flat integers.
        if (graph.valueType(index) != core::ValueType::Logic) {
            invalidStatePort(graph, port, "state indices must be logic values");
        }
    }
}

inline StateReadPort decodeStateRead(const core::Graph &graph, core::OperationId port,
                                     const StateLayout &state)
{
    namespace grh = dialect::grh;
    const auto kind = graph.opKind(port);
    const bool latch = kind == grh::op::latchReadPort;
    const bool indexed = kind == grh::op::registerReadArrayPort;
    if (!latch && !grh::isRegisterReadPortKind(kind)) {
        invalidStatePort(graph, port, "expected a GRH state read port");
    }
    verifyStatePortTarget(graph, port, state, latch);

    const auto indices = graph.opOperands(port);
    const auto count = indexed ? grh::arrayPortIndexCount(graph, port)
                               : std::optional<std::size_t>{0};
    const auto results = graph.opResults(port);
    if (!count || *count != indices.size() || *count > state.type.shape.size() ||
        results.size() != 1) {
        invalidStatePort(graph, port, "invalid state read operands, rank or result count");
    }
    verifyStateIndices(graph, port, indices);
    const auto rows = state.prefixRows(*count);
    const auto result = results.front();
    if (graph.valueWidth(result) != static_cast<int32_t>(rows * state.rowWidth) ||
        graph.valueType(result) != state.type.kind) {
        invalidStatePort(graph, port, "state read result has an incompatible type");
    }
    // Whole reads can carry any tiling of the same flat bit sequence. An
    // indexed read may be flat or describe the exact remaining shape.
    const auto shape = graph.valueShape(result);
    if (indexed && !shape.empty() &&
        !std::ranges::equal(shape, std::span(state.type.shape).subspan(*count))) {
        invalidStatePort(graph, port, "state read result shape differs from the selected subarray");
    }
    return {port, result, indices, rows};
}

inline StateWritePort decodeStateWrite(const core::Graph &graph, core::OperationId port,
                                       const StateLayout &state)
{
    namespace grh = dialect::grh;
    const auto kind = graph.opKind(port);
    const bool latch = kind == grh::op::latchWritePort;
    const bool masked = latch || kind == grh::op::registerWriteMaskPort ||
                        kind == grh::op::registerWriteArrayMaskPort;
    const bool indexed = kind == grh::op::registerWriteArrayPort ||
                         kind == grh::op::registerWriteArrayMaskPort;
    const bool fill = kind == grh::op::registerFillPort;
    if (!latch && !grh::isRegisterWritePortKind(kind)) {
        invalidStatePort(graph, port, "expected a GRH state write port");
    }
    verifyStatePortTarget(graph, port, state, latch);

    const auto operands = graph.opOperands(port);
    const auto eventStart = grh::firstEventOperandIndex(graph, port);
    const auto indexCount = indexed ? grh::arrayPortIndexCount(graph, port)
                                    : std::optional<std::size_t>{0};
    const auto attrs = graph.opAttrRange(port);
    const auto order = attrs.find("writerOrder");
    const auto writerOrder = order ? order->value().get<int64_t>() : std::nullopt;
    if (!writerOrder || *writerOrder < 0) {
        invalidStatePort(graph, port, "writerOrder must be a nonnegative integer");
    }
    if (!eventStart || !indexCount || *indexCount > state.type.shape.size() ||
        !graph.opResults(port).empty()) {
        invalidStatePort(graph, port, "invalid state write operands, rank or result count");
    }

    const auto edgeAttr = attrs.find("eventEdge");
    const auto edges = edgeAttr ? edgeAttr->value().get<std::vector<std::string>>() : std::nullopt;
    const auto events = operands.subspan(*eventStart);
    if ((edgeAttr && !edges) || (latch ? !events.empty() : events.empty()) ||
        (edges ? edges->size() : 0) != events.size()) {
        invalidStatePort(graph, port, "event operands disagree with the state write eventEdge layout");
    }
    const auto enable = operands.front();
    const auto oneBitLogic = [&](core::ValueId value) {
        return graph.valueWidth(value) == 1 && graph.valueType(value) == core::ValueType::Logic;
    };
    if (!oneBitLogic(enable) || !std::ranges::all_of(events, oneBitLogic)) {
        invalidStatePort(graph, port, "write enable and event operands must be one-bit logic");
    }

    const auto rows = state.prefixRows(*indexCount);
    const auto indices = operands.subspan(1, *indexCount);
    verifyStateIndices(graph, port, indices);
    const auto dataWidth = static_cast<int32_t>((fill ? 1 : rows) * state.rowWidth);
    const auto data = operands[1 + *indexCount];
    const auto mask = masked ? operands[2 + *indexCount] : core::ValueId{};
    if (graph.valueWidth(data) != dataWidth || graph.valueType(data) != state.type.kind ||
        (masked && (graph.valueWidth(mask) != dataWidth || graph.valueType(mask) != core::ValueType::Logic))) {
        invalidStatePort(graph, port, "write data or mask has an incompatible type");
    }
    return {port, enable, data, mask, indices, events,
            edges.value_or(core::StringListView{}), *writerOrder, rows, fill};
}

} // namespace wolvrix::lib::emit::detail

#endif
