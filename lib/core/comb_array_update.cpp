#include "core/comb_array_update.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>

namespace wolvrix::lib::grh {
namespace {

std::string checkBase(const LogicalType& type) {
    if (type.kind != ValueType::Logic || type.shape.empty())
        return "base must be a shaped Logic value";
    try { type.validate(); }
    catch (const std::exception& error) { return error.what(); }
    return {};
}

std::string checkEntry(const Graph& graph, const LogicalType& base, const CombArrayUpdateEntry& entry) {
    if (entry.indices.size() > base.shape.size()) return "index count exceeds array rank";
    const auto enable = graph.valueLogicalType(entry.enable);
    if (enable.kind != ValueType::Logic || enable.width != 1 || enable.isSigned || !enable.shape.empty())
        return "enable must be an unsigned one-bit scalar Logic value";
    if (base.domain == LogicDomain::TwoState && enable.domain != LogicDomain::TwoState)
        return "TwoState updates require TwoState enable";
    LogicalType expected = base;
    for (std::size_t axis = 0; axis < entry.indices.size(); ++axis) {
        const auto index = graph.valueLogicalType(entry.indices[axis]);
        if (index.kind != ValueType::Logic || index.width <= 0 || index.isSigned || !index.shape.empty())
            return "indices must be positive-width unsigned scalar Logic values";
        if (base.domain == LogicDomain::TwoState && index.domain != LogicDomain::TwoState)
            return "TwoState updates require TwoState indices";
        expected.width /= base.shape[axis];
    }
    expected.shape.erase(expected.shape.begin(), expected.shape.begin() + entry.indices.size());
    if (graph.valueLogicalType(entry.data) != expected)
        return "data must match the addressed suffix array's full LogicalType";
    return {};
}

} // namespace

CombArrayUpdateView::CombArrayUpdateView(const Graph& graph, OperationId operation) {
    if (graph.opKind(operation) != OperationKind::kCombArrayUpdate)
        throw std::invalid_argument("CombArrayUpdateView requires kCombArrayUpdate");
    operands_ = graph.opOperands(operation);
    const auto attribute = graph.opAttrRange(operation).find("indexCounts");
    if (!attribute || attribute->value().kind() != AttrValueKind::IntList)
        throw std::invalid_argument("kCombArrayUpdate requires indexCounts:int[]");
    counts_ = attribute->value().asIntList();
    if (counts_.empty() || operands_.empty())
        throw std::invalid_argument("kCombArrayUpdate requires a base and at least one update");
    std::size_t offset = 1;
    for (const int64_t count : counts_) {
        if (count < 0 || static_cast<uint64_t>(count) > std::numeric_limits<std::size_t>::max() - 2)
            throw std::invalid_argument("kCombArrayUpdate index count is negative or overflows");
        const auto groupSize = static_cast<std::size_t>(count) + 2;
        if (offset > operands_.size() || groupSize > operands_.size() - offset)
            throw std::invalid_argument("kCombArrayUpdate operand groups exceed the operand list");
        offset += groupSize;
    }
    if (offset != operands_.size())
        throw std::invalid_argument("kCombArrayUpdate has operands outside its declared groups");
}

CombArrayUpdateEntry CombArrayUpdateView::Iterator::operator*() const {
    const auto count = static_cast<std::size_t>(view_->counts_[group_]);
    return {view_->operands_[offset_], view_->operands_.subspan(offset_ + 1, count),
            view_->operands_[offset_ + count + 1]};
}

CombArrayUpdateView::Iterator& CombArrayUpdateView::Iterator::operator++() {
    offset_ += static_cast<std::size_t>(view_->counts_[group_]) + 2;
    ++group_;
    return *this;
}

std::string verifyCombArrayUpdate(const Graph& graph, OperationId operation) {
    try {
        const CombArrayUpdateView view(graph, operation);
        const auto type = graph.valueLogicalType(view.base());
        if (auto problem = checkBase(type); !problem.empty()) return problem;
        const auto results = graph.opResults(operation);
        if (results.size() != 1 || graph.valueLogicalType(results.front()) != type)
            return "result must have the base array's full LogicalType";
        std::size_t ordinal = 0;
        for (const auto entry : view) {
            if (auto problem = checkEntry(graph, type, entry); !problem.empty())
                return "update " + std::to_string(ordinal) + ": " + problem;
            ++ordinal;
        }
        return {};
    } catch (const std::exception& error) { return error.what(); }
}

slang::SVInt evaluateCombArrayUpdate(const Graph& graph, OperationId operation,
                               std::span<const slang::SVInt> values) {
    if (auto problem = verifyCombArrayUpdate(graph, operation); !problem.empty())
        throw std::invalid_argument("kCombArrayUpdate: " + problem);
    const auto operands = graph.opOperands(operation);
    if (values.size() != operands.size())
        throw std::invalid_argument("kCombArrayUpdate evaluation operand count mismatch");
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (values[i].getBitWidth() != static_cast<uint32_t>(graph.valueWidth(operands[i])))
            throw std::invalid_argument("kCombArrayUpdate evaluation operand width mismatch");
        if (graph.valueDomain(operands[i]) == LogicDomain::TwoState && values[i].hasUnknown())
            throw std::invalid_argument("kCombArrayUpdate TwoState operand contains X/Z");
    }
    const CombArrayUpdateView view(graph, operation);
    const auto type = graph.valueLogicalType(view.base());
    const auto leafWidth = type.leafWidth();
    const int64_t leaves = type.width / leafWidth;
    auto result = values.front();
    std::vector<int64_t> coordinates(type.shape.size());
    std::vector<slang::SVInt> updatedLeaves;
    updatedLeaves.reserve(static_cast<std::size_t>(leaves));
    std::size_t operand = 1;
    for (const auto entry : view) {
        updatedLeaves.clear();
        const auto& data = values[operand + entry.indices.size() + 1];
        int64_t suffixLeaves = leaves;
        for (std::size_t axis = 0; axis < entry.indices.size(); ++axis)
            suffixLeaves /= type.shape[axis];
        for (int64_t leaf = 0; leaf < leaves; ++leaf) {
            auto remainder = leaf;
            for (std::size_t axis = type.shape.size(); axis-- > 0;) {
                coordinates[axis] = remainder % type.shape[axis];
                remainder /= type.shape[axis];
            }
            auto match = static_cast<slang::logic_t>(values[operand]);
            for (std::size_t axis = 0; axis < entry.indices.size(); ++axis) {
                auto index = values[operand + axis + 1];
                index.setSigned(false);
                const auto coordinateWidth = std::max<uint32_t>(1, std::bit_width(static_cast<uint64_t>(coordinates[axis])));
                const auto width = std::max(index.getBitWidth(), coordinateWidth);
                match = match & (index.zext(width) == slang::SVInt(width, static_cast<uint64_t>(coordinates[axis]), false));
            }
            const int32_t begin = static_cast<int32_t>(leaf * leafWidth);
            const int32_t dataBegin = static_cast<int32_t>((leaf % suffixLeaves) * leafWidth);
            const auto prior = result.slice(begin + leafWidth - 1, begin);
            const auto payload = data.slice(dataBegin + leafWidth - 1, dataBegin);
            // Rebuild instead of SVInt::set: its known-to-unknown promotion
            // does not preserve all prior known words in the vendored version.
            updatedLeaves.push_back(slang::SVInt::conditional(slang::SVInt(match), payload, prior));
        }
        std::reverse(updatedLeaves.begin(), updatedLeaves.end());
        result = slang::SVInt::concat(updatedLeaves);
        operand += entry.indices.size() + 2;
    }
    result.setSigned(type.isSigned);
    return result;
}

ValueId Graph::createCombArrayUpdate(ValueId base, std::span<const CombArrayUpdateEntry> updates) {
    const auto type = valueLogicalType(base);
    if (auto problem = checkBase(type); !problem.empty())
        throw std::invalid_argument("kCombArrayUpdate: " + problem);
    if (updates.empty()) throw std::invalid_argument("kCombArrayUpdate requires at least one update");
    std::size_t operandCount = 1;
    for (const auto& entry : updates) {
        if (auto problem = checkEntry(*this, type, entry); !problem.empty())
            throw std::invalid_argument("kCombArrayUpdate: " + problem);
        if (entry.indices.size() > std::numeric_limits<std::size_t>::max() - 2 ||
            operandCount > std::numeric_limits<std::size_t>::max() - entry.indices.size() - 2)
            throw std::overflow_error("kCombArrayUpdate operand count overflows");
        operandCount += entry.indices.size() + 2;
    }
    // Copy borrowed references before allocating values, operations or attrs.
    std::vector<ValueId> operands;
    std::vector<int64_t> counts;
    operands.reserve(operandCount);
    counts.reserve(updates.size());
    operands.push_back(base);
    for (const auto& entry : updates) {
        counts.push_back(static_cast<int64_t>(entry.indices.size()));
        operands.push_back(entry.enable);
        operands.insert(operands.end(), entry.indices.begin(), entry.indices.end());
        operands.push_back(entry.data);
    }
    const auto result = createValue(type);
    const auto operation = createTemporaryOperation(OperationKind::kCombArrayUpdate);
    for (const auto operand : operands) addOperand(operation, operand);
    addResult(operation, result);
    setAttr(operation, "indexCounts", std::move(counts));
    return result;
}

} // namespace wolvrix::lib::grh
