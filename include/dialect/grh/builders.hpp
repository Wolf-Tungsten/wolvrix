#ifndef WOLVRIX_DIALECT_GRH_BUILDERS_HPP
#define WOLVRIX_DIALECT_GRH_BUILDERS_HPP

#include "core/wolvrix.hpp"

namespace wolvrix::lib::dialect::grh {

// The declared type and initialization are stored as attributes on each state op.
enum class InitKind { Constant, Fill, Readmem, Random, PlusargMatch, PlusargMiss, PlusargValue };

struct InitStep {
    InitKind kind = InitKind::Constant;
    std::string value;
    std::string file;
    std::string format;
    std::optional<int64_t> start;
    std::optional<int64_t> count;
    std::optional<int64_t> seed;
    bool random = false;
    friend bool operator==(const InitStep&, const InitStep&) = default;
};

using InitSpec = std::vector<InitStep>;
[[nodiscard]] bool isRegisterReadPortKind(core::OperationKind kind) noexcept;
[[nodiscard]] bool isRegisterWritePortKind(core::OperationKind kind) noexcept;
// Event operands follow the update payload. Array ports encode their count in eventEdge.
[[nodiscard]] std::optional<std::size_t> firstEventOperandIndex(const core::Operation& op);
[[nodiscard]] std::optional<std::size_t> firstEventOperandIndex(const core::Graph& graph, core::OperationId op);
[[nodiscard]] std::optional<std::size_t> arrayPortIndexCount(const core::Operation& op);
[[nodiscard]] std::optional<std::size_t> arrayPortIndexCount(const core::Graph& graph, core::OperationId op);
core::LogicalType stateLogicalType(const core::Graph& graph, core::OperationId declaration);
void setStateLogicalType(core::Graph& graph, core::OperationId declaration, const core::LogicalType& type);
InitSpec explicitStateInitSpec(const core::Graph& graph, core::OperationId declaration);
InitSpec stateInitSpec(const core::Graph& graph, core::OperationId declaration);
void setStateInitSpec(core::Graph& graph, core::OperationId declaration, const InitSpec& steps);
void validateInitSpec(const core::LogicalType& type, const InitSpec& steps);

class WriterOrder {
public:
    void assign(core::Graph& graph, core::OperationId writer, std::string_view state);

private:
    std::unordered_map<std::string, int64_t> nextOrders_;
    bool initialized_ = false;
};

core::ValueId createArray(core::Graph& graph, std::span<const core::ValueId> elements);
// Replace uses directly for equal types, or insert a grh.assign with the original
// value's type when both values can represent the same bits.
core::ValueId replaceAllUsesWithView(core::Graph& graph, core::ValueId from, core::ValueId to);

} // namespace wolvrix::lib::dialect::grh

#endif
