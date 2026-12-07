#include "transform/grhsim-guide/static-activity.hpp"

#include "core/attributes.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <charconv>
#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace wolvrix::lib::transform::guide {
namespace {
using namespace core;

constexpr std::string_view passName = "grhsim-guide-static-activity";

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

class StaticActivityPass final : public Pass {
public:
    StaticActivityPass(std::string top, std::size_t threads)
        : Pass(std::string(passName), std::string(passName)), top_(std::move(top)), threads_(threads)
    {
    }

    PassResult run() override
    {
        PassResult result;
        try {
            for (auto* graph : selectGraphs()) {
                if (graph->metadata(simplify::importMetadata) != AttributeValue(true))
                    throw std::runtime_error("Stage-one import is required for " + graph->symbol());
                result.changed |= annotateActivity(*graph, threads_);
            }
        } catch (const std::exception& exception) {
            error(exception.what());
            result.failed = true;
        }
        return result;
    }

private:
    std::vector<Graph*> selectGraphs()
    {
        if (!top_.empty()) {
            auto* graph = design().findGraph(top_);
            if (!graph)
                throw std::runtime_error("Unknown stage-one top " + top_);
            return {graph};
        }
        if (graphKernel())
            return graphs();
        std::vector<Graph*> tops;
        for (const auto& name : design().topGraphs())
            tops.push_back(design().findGraph(name));
        if (tops.empty() && design().graphs().size() == 1)
            tops = graphs();
        if (tops.empty())
            throw std::runtime_error("Stage one requires a top graph or -top=NAME");
        return tops;
    }

    std::string top_;
    std::size_t threads_;
};
} // namespace

bool annotateActivity(Graph& graph, std::size_t threads)
{
    const auto operations = graph.operations();
    std::vector<uint8_t> differs(operations.size());
    simplify::parallelFor(operations.size(), threads, [&](std::size_t i) {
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

double sumOperationActivity(const Graph& graph, std::size_t threads)
{
    const auto operations = graph.operations();
    // Keep the duplication budget's floating-point reduction independent of thread count.
    constexpr std::size_t shardSize = 1024;
    const std::size_t shardCount = (operations.size() + shardSize - 1) / shardSize;
    std::vector<double> sums(shardCount);
    simplify::parallelFor(shardCount, threads, [&](std::size_t shard) {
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

std::unique_ptr<core::Pass> makeGuideStaticActivityPass(std::span<const std::string_view> arguments,
                                                      std::string& error)
{
    std::string top;
    std::size_t threads = 1;
    std::unordered_set<std::string_view> seen;
    for (const auto argument : arguments) {
        const auto separator = argument.find('=');
        const auto key = argument.substr(0, separator);
        const auto value = separator == std::string_view::npos ? std::string_view{} : argument.substr(separator + 1);
        if (!value.empty() && seen.insert(key).second) {
            if (key == "-top") {
                top = value;
                continue;
            }
            if (key == "-threads") {
                const auto end = value.data() + value.size();
                const auto parsed = std::from_chars(value.data(), end, threads);
                if (parsed.ec == std::errc{} && parsed.ptr == end && threads > 0)
                    continue;
            }
        }
        error = "Invalid " + std::string(passName) + " option: " + std::string(argument);
        return nullptr;
    }
    return std::make_unique<StaticActivityPass>(std::move(top), threads);
}

} // namespace wolvrix::lib::transform::guide
