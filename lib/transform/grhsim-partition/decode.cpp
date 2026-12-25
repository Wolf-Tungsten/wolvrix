#include "transform/grhsim-partition/decode.hpp"

#include "../scalar-logic.hpp"
#include "core/attributes.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <stdexcept>
#include <tuple>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
namespace op = dialect::grh::op;
using detail::indexMask;
using detail::scalarIndex;

struct DecodeCandidate {
    ValueId input;
    DecodeRow row;
};

std::optional<DecodeCandidate> decodeCandidate(const Graph& graph, OperationId operation)
{
    const auto operands = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    if (operands.size() != 2 || results.size() != 1 || !scalarIndex(graph, results[0]) ||
        graph.valueWidth(results[0]) != 1)
        return std::nullopt;
    const auto isConstant = [&](ValueId value) {
        const auto producer = graph.valueDef(value);
        return producer && graph.opKind(producer) == op::constant;
    };
    const bool leftConstant = isConstant(operands[0]);
    if (leftConstant == isConstant(operands[1]))
        return std::nullopt;
    const auto input = operands[leftConstant ? 1 : 0];
    const auto literalValue = operands[leftConstant ? 0 : 1];
    const auto width = graph.valueWidth(input);
    const auto literalWidth = graph.valueWidth(literalValue);
    if (!scalarIndex(graph, input) || !scalarIndex(graph, literalValue) || width > 64 || literalWidth > 64)
        return std::nullopt;
    auto bits = detail::scalarLogicLiteral(graph, literalValue, 64);
    if (!bits || bits->hasUnknown())
        return std::nullopt;
    const bool sign = graph.valueSigned(input) && graph.valueSigned(literalValue);
    const auto compareWidth = std::max(width, literalWidth);
    bits->setSigned(sign);
    auto extended = bits->resize(compareWidth);
    extended.setSigned(false);
    const auto raw = extended.as<uint64_t>().value();
    const auto lowMask = indexMask(width);
    const auto constant = raw & lowMask;
    const bool negative = sign && (constant & (uint64_t{1} << (width - 1)));
    const auto restored = negative ? constant | (indexMask(compareWidth) & ~lowMask) : constant;
    if (restored != raw)
        return std::nullopt;
    return DecodeCandidate{input, {constant, operation, results[0]}};
}

auto decodeOrder(const DecodeCandidate& candidate)
{
    return std::tuple{candidate.input.index, candidate.row.constant, candidate.row.operation.index};
}

} // namespace

bool annotateDecodeFamilies(Graph& graph, std::span<const uint32_t> lanes)
{
    if (graph.metadata(simplify::fixedPointBodyMetadata) == AttributeValue(true))
        return false;
    std::vector<DecodeCandidate> candidates;
    std::vector<OperationId> previouslyMarked;
    const bool alreadyMarked = graph.metadata(decodeFamilyCountMetadata).has_value();
    for (const auto operation : graph.operations()) {
        if (graph.opKind(operation) != op::eq)
            continue;
        if (const auto candidate = decodeCandidate(graph, operation))
            candidates.push_back(*candidate);
        if (alreadyMarked && graph.opAttrRange(operation).find(decodeFamilyAttr))
            previouslyMarked.push_back(operation);
    }
    std::ranges::sort(candidates, {}, decodeOrder);
    candidates.erase(std::unique(candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
        return left.input == right.input && left.row.constant == right.row.constant;
    }), candidates.end());
    std::unordered_set<OperationId, OperationIdHash> marked;
    int64_t count = 0;
    int64_t comparisons = 0;
    bool changed = false;
    for (auto first = candidates.begin(); first != candidates.end();) {
        const auto end = std::find_if(first, candidates.end(), [&](const auto& candidate) {
            return candidate.input != first->input;
        });
        if (end - first >= static_cast<std::ptrdiff_t>(minDecodeRows) &&
            (lanes.empty() || std::all_of(first, end, [&](const auto& candidate) {
                return lanes[candidate.row.operation.index] == lanes[first->row.operation.index];
            }))) {
            for (auto row = first; row != end; ++row) {
                const auto operation = row->row.operation;
                if (readAttribute<int64_t>(graph, operation, decodeFamilyAttr) != count) {
                    graph.setAttr(operation, decodeFamilyAttr, count);
                    changed = true;
                }
                if (alreadyMarked)
                    marked.insert(operation);
            }
            ++count;
            comparisons += end - first;
        }
        first = end;
    }
    for (const auto operation : previouslyMarked)
        if (!marked.contains(operation))
            changed |= graph.eraseAttr(operation, decodeFamilyAttr);
    const auto publishCount = [&](std::string_view key, int64_t number) {
        if (number == 0) {
            changed |= graph.eraseMetadata(key);
        } else if (graph.metadata(key) != AttributeValue(number)) {
            graph.setMetadata(key, number);
            changed = true;
        }
    };
    publishCount(decodeFamilyCountMetadata, count);
    publishCount(decodeComparisonCountMetadata, comparisons);
    return changed;
}

std::vector<DecodeFamily> readDecodeFamilies(const Graph& graph)
{
    const auto count = graph.metadata(decodeFamilyCountMetadata);
    const auto comparisons = graph.metadata(decodeComparisonCountMetadata);
    if (!count && !comparisons)
        return {};
    const auto* total = count ? std::get_if<int64_t>(&*count) : nullptr;
    const auto* ops = comparisons ? std::get_if<int64_t>(&*comparisons) : nullptr;
    if (!total || *total <= 0 || !ops || *ops <= 0 || *total > *ops / static_cast<int64_t>(minDecodeRows) ||
        static_cast<uint64_t>(*ops) > graph.operations().size() ||
        graph.metadata(simplify::fixedPointBodyMetadata) == AttributeValue(true))
        throw std::invalid_argument("Invalid stage-one decode family census");
    std::vector<DecodeFamily> result(static_cast<std::size_t>(*total));
    int64_t found = 0;
    for (const auto operation : graph.operations()) {
        if (graph.opKind(operation) != op::eq)
            continue;
        const auto family = readAttribute<int64_t>(graph, operation, decodeFamilyAttr);
        if (!family)
            continue;
        const auto candidate = decodeCandidate(graph, operation);
        if (*family < 0 || *family >= *total || !candidate)
            throw std::invalid_argument("Invalid stage-one decoder comparison " + graph.operationDisplayName(operation));
        auto& entry = result[static_cast<std::size_t>(*family)];
        if (entry.input && entry.input != candidate->input)
            throw std::invalid_argument("Stage-one decoder family inputs differ");
        entry.input = candidate->input;
        entry.rows.push_back(candidate->row);
        ++found;
    }
    if (found != *ops)
        throw std::invalid_argument("Stage-one decoder comparison count disagrees with annotations");
    std::unordered_set<ValueId, ValueIdHash> inputs;
    for (auto& family : result) {
        std::ranges::sort(family.rows, {}, &DecodeRow::constant);
        if (family.rows.size() < minDecodeRows || !inputs.insert(family.input).second ||
            std::ranges::adjacent_find(family.rows, {}, &DecodeRow::constant) != family.rows.end())
            throw std::invalid_argument("Stage-one decoder family requires distinct inputs and constants");
    }
    return result;
}

} // namespace wolvrix::lib::transform::partition
