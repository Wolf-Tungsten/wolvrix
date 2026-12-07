#include "transform/grhsim-simplify/simplify.hpp"

#include "core/attributes.hpp"

#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;

void checkRate(double rate)
{
    if (!std::isfinite(rate) || rate < 0.0 || rate > 1.0)
        throw std::invalid_argument("Stage-one activity must be a finite value in [0, 1]");
}

double graphActivity(const Graph& graph)
{
    const auto rate = graph.metadata(activityMetadata);
    return rate ? std::get<double>(*rate) : defaultActivity;
}

std::string rateString(double rate)
{
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << std::setprecision(std::numeric_limits<double>::max_digits10) << rate;
    return stream.str();
}
} // namespace

bool annotateActivity(Graph& graph, std::size_t threads)
{
    const auto operations = graph.operations();
    std::vector<uint8_t> differs(operations.size());
    parallelFor(operations.size(), threads, [&](std::size_t i) {
        const auto rate = readAttribute<double>(graph, operations[i], activityAttr);
        differs[i] = rate != defaultActivity;
    });
    bool changed = false;
    for (std::size_t i = 0; i < operations.size(); ++i) {
        if (differs[i]) {
            graph.setAttr(operations[i], activityAttr, defaultActivity);
            changed = true;
        }
    }
    if (graph.metadata(activityMetadata) != AttributeValue(defaultActivity)) {
        graph.setMetadata(activityMetadata, defaultActivity);
        changed = true;
    }
    return graph.eraseMetadata(valueActivitiesMetadata) || changed;
}

double activity(const Graph& graph, OperationId operation)
{
    const auto rate = readAttribute<double>(graph, operation, activityAttr);
    return rate ? *rate : graphActivity(graph);
}

double activity(const Graph& graph, ValueId value)
{
    if (const auto overrides = graph.metadata(valueActivitiesMetadata)) {
        const auto name = graph.valueDisplayName(value);
        const auto& rows = std::get<std::vector<std::string>>(*overrides);
        for (std::size_t i = 0; i + 1 < rows.size(); i += 2) {
            if (rows[i] == name)
                return std::stod(rows[i + 1]);
        }
    }
    return graphActivity(graph);
}

void setActivity(Graph& graph, OperationId operation, double rate)
{
    checkRate(rate);
    graph.setAttr(operation, activityAttr, rate);
}

void setActivity(Graph& graph, ValueId value, double rate)
{
    checkRate(rate);
    graph.materializeInternalSymbols();
    const auto name = graph.valueDisplayName(value);
    auto rows = std::get<std::vector<std::string>>(
        graph.metadata(valueActivitiesMetadata).value_or(std::vector<std::string>{}));
    for (std::size_t i = 0; i + 1 < rows.size(); i += 2) {
        if (rows[i] == name) {
            rows[i + 1] = rateString(rate);
            graph.setMetadata(valueActivitiesMetadata, std::move(rows));
            return;
        }
    }
    rows.push_back(name);
    rows.push_back(rateString(rate));
    graph.setMetadata(valueActivitiesMetadata, std::move(rows));
}

double evaluateModel(const Graph& graph, std::size_t threads, std::span<const OperationId> excluded)
{
    auto operations = graph.operations();
    std::vector<OperationId> retained;
    if (!excluded.empty()) {
        retained.reserve(operations.size() - excluded.size());
        const auto byIndex = [](OperationId lhs, OperationId rhs) { return lhs.index < rhs.index; };
        // Keep the same order and shard boundaries as a model evaluation after erasure.
        std::ranges::set_difference(operations, excluded, std::back_inserter(retained), byIndex);
        operations = retained;
    }
    // Fixed-size shards and an ordered final reduction give a stable floating-point result.
    constexpr std::size_t shardSize = 1024;
    const std::size_t shardCount = (operations.size() + shardSize - 1) / shardSize;
    std::vector<double> sums(shardCount);
    parallelFor(shardCount, threads, [&](std::size_t shard) {
        const auto begin = shard * shardSize;
        const auto end = std::min(begin + shardSize, operations.size());
        for (std::size_t i = begin; i < end; ++i) {
            const auto rate = activity(graph, operations[i]);
            checkRate(rate);
            sums[shard] += rate * unitCost;
        }
    });
    double total = 0.0;
    for (const auto sum : sums)
        total += sum;
    return total;
}
} // namespace wolvrix::lib::transform::simplify
