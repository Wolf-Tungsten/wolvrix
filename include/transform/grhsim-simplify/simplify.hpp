#ifndef WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_HPP

#include "core/transform.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <filesystem>
#include <thread>

namespace wolvrix::lib::transform::simplify {

inline constexpr auto fixedPoint = static_cast<core::OperationKind>(0x10020);
inline constexpr std::string_view sourceAttr = "f54.source";
inline constexpr std::string_view valueSourcesMetadata = "f54.value-sources";
inline constexpr std::string_view importMetadata = "f54.stage1-imported";
inline constexpr std::string_view activityAttr = "f54.activity";
inline constexpr std::string_view activityMetadata = "f54.activity-default";
inline constexpr std::string_view valueActivitiesMetadata = "f54.value-activities";
inline constexpr std::string_view modelVersion = "f54-m1-r01-v1";
inline constexpr double defaultActivity = 1.0;
inline constexpr double unitCost = 1.0;
inline constexpr std::array<std::string_view, 5> assemblyRewriteNames{
    "concat-slice", "array-element", "mux-slice", "field-compare", "dead-assembly",
};
// Per-axis facts for sliceArray and registerReadArrayPort. A constant of -1
// denotes a dynamic axis. An in-bounds bit requires no runtime range check.
inline constexpr std::string_view readConstantIndicesAttr = "f54ReadConstantIndices";
inline constexpr std::string_view readInBoundsAttr = "f54ReadInBounds";
inline constexpr std::array<std::string_view, 3> readRewriteNames{
    "constant-index", "range-proof", "array-mux",
};
inline constexpr std::size_t minDecodeRows = 8;
inline constexpr std::string_view decodeFamilyAttr = "f54.decode-family";
inline constexpr std::string_view decodeFamilyCountMetadata = "f54.decode-family-count";
inline constexpr std::string_view decodeComparisonCountMetadata = "f54.decode-comparison-count";

struct DecodeRow {
    uint64_t constant;
    core::OperationId operation;
    core::ValueId result;
    bool operator==(const DecodeRow&) const = default;
};

struct DecodeFamily {
    core::ValueId input;
    std::vector<DecodeRow> rows; // Increasing raw index value.
    bool operator==(const DecodeFamily&) const = default;
};

// Workers read shared graph data and write only their assigned output rows.
// Callers commit edits to the graph after all workers join.
template <typename Body>
void parallelFor(std::size_t count, std::size_t threads, Body&& body)
{
    const std::size_t workers = std::min(count, threads);
    if (workers <= 1) {
        for (std::size_t i = 0; i < count; ++i)
            body(i);
        return;
    }
    std::vector<std::exception_ptr> failures(workers);
    {
        std::vector<std::jthread> pool;
        pool.reserve(workers - 1);
        const auto run = [&](std::size_t worker) {
            const auto start = worker * (count / workers) + std::min(worker, count % workers);
            const auto end = start + count / workers + (worker < count % workers ? 1 : 0);
            try {
                for (std::size_t i = start; i < end; ++i)
                    body(i);
            } catch (...) {
                failures[worker] = std::current_exception();
            }
        };
        for (std::size_t worker = 1; worker < workers; ++worker)
            pool.emplace_back(run, worker);
        run(0);
    }
    for (const auto& failure : failures)
        if (failure)
            std::rethrow_exception(failure);
}

bool importGraph(core::Graph& graph, std::size_t threads);
bool normalizeGraph(core::Graph& graph, std::size_t threads);
std::string verifyFixedPoint(const core::Graph& graph, core::OperationId operation);

bool annotateActivity(core::Graph& graph, std::size_t threads);
double activity(const core::Graph& graph, core::OperationId operation);
double activity(const core::Graph& graph, core::ValueId value);
void setActivity(core::Graph& graph, core::OperationId operation, double rate);
void setActivity(core::Graph& graph, core::ValueId value, double rate);
bool eliminateDeadCode(core::Graph& graph, std::size_t threads, bool requireModelDecrease = false);
bool eliminateGraph(core::Graph& graph, std::size_t threads, bool requireModelDecrease);
bool shareGraph(core::Graph& graph, std::size_t threads);
bool cheapenGraph(core::Graph& graph, std::size_t threads);
std::string verifyReadAccess(const core::Graph& graph, core::OperationId operation);
bool annotateDecodeFamilies(core::Graph& graph);
std::vector<DecodeFamily> readDecodeFamilies(const core::Graph& graph);
struct StateOptions {
    bool coalesce = true;
    bool selfHold = true;
    bool identity = true;
    bool invariant = true;
    bool unread = true;
    bool duplicate = true;
    bool groups = true;
};
struct StateStats {
    int64_t coalesce = 0;
    int64_t mutuallyExclusive = 0;
    int64_t selfHold = 0;
    int64_t identity = 0;
    int64_t invariant = 0;
    int64_t unread = 0;
    int64_t duplicate = 0;
    int64_t groups = 0;
    int64_t groupedWrites = 0;
};
inline constexpr std::string_view writeGroupAttr = "f54.state.write-group";
bool isAlwaysEnabled(const core::Graph& graph, core::ValueId enable);
bool optimizeStateWrites(core::Graph& graph, std::size_t threads,
                         const StateOptions& options, bool preserveRounds, StateStats& stats);
bool optimizeStateDeclarations(core::Graph& graph, std::size_t threads,
                               const StateOptions& options, bool preserveRounds, StateStats& stats);
std::unordered_set<core::ValueId, core::ValueIdHash> externalPortValues(const core::Graph& graph);
double evaluateModel(const core::Graph& graph, std::size_t threads,
                     std::span<const core::OperationId> excluded = {});
std::vector<std::string> verifyGraph(const core::Graph& graph, std::size_t threads);
void writeCheckpoint(const core::Design& design, std::vector<std::string> tops,
                     const std::filesystem::path& path);

std::unique_ptr<core::Pass> makeSimplifyPass(std::string_view name,
                                           std::span<const std::string_view> arguments,
                                           std::string& error);

} // namespace wolvrix::lib::transform::simplify

#endif
