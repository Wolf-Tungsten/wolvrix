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
inline constexpr std::string_view sourceAttr = "grhsim.simplify.source";
inline constexpr std::string_view valueSourcesMetadata = "grhsim.simplify.value-sources";
inline constexpr std::string_view importMetadata = "grhsim.simplify.imported";
inline constexpr std::string_view fixedPointBodyMetadata = "grhsim.simplify.fixed-point-body";
inline constexpr std::string_view fixedPointBodyPrefix = "grhsim.simplify.fixedpoint.";
inline constexpr std::array<std::string_view, 5> assemblyRewriteNames{
    "concat-slice", "array-element", "mux-slice", "field-compare", "dead-assembly",
};
// Per-axis facts for sliceArray and registerReadArrayPort. A constant of -1
// denotes a dynamic axis. An in-bounds bit requires no runtime range check.
inline constexpr std::string_view readConstantIndicesAttr = "grhsim.simplify.read.constant-indices";
inline constexpr std::string_view readInBoundsAttr = "grhsim.simplify.read.in-bounds";
inline constexpr std::array<std::string_view, 3> readRewriteNames{
    "constant-index", "range-proof", "array-mux",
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

bool eliminateDeadCode(core::Graph& graph, std::size_t threads, bool requireDeadOperation = false, bool keepDeclared = true);
bool reclaimStateOperands(core::Graph& graph, std::vector<core::ValueId> pending, bool keepDeclared = true);
bool eliminateGraph(core::Graph& graph, std::size_t threads, bool requireDeadOperation, bool keepDeclared = true);
bool shareGraph(core::Graph& graph, std::size_t threads, bool keepDeclared = true);
bool cheapenGraph(core::Graph& graph, std::size_t threads, bool keepDeclared = true);
void refreshReadAccesses(core::Graph& graph);
std::string verifyReadAccess(const core::Graph& graph, core::OperationId operation);

struct StateOptions {
    bool coalesce = true;
    bool selfHold = true;
    bool identity = true;
    bool invariant = true;
    bool unread = true;
    bool duplicate = true;
    bool groups = true;
    bool splitArrays = true;
    bool packNarrow = false;
    bool keepDeclared = true;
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
    int64_t splitArrays = 0;
    int64_t splitArrayLeaves = 0;
};
inline constexpr std::string_view writeGroupAttr = "grhsim.simplify.state.write-group";
bool isAlwaysEnabled(const core::Graph& graph, core::ValueId enable);
bool optimizeStateWrites(core::Graph& graph, std::size_t threads,
                         const StateOptions& options, bool preserveRounds, StateStats& stats);
bool foldClockGates(core::Graph& graph, const StateOptions& options, StateStats& stats);
bool packNarrowStates(core::Graph& graph, std::size_t threads, bool keepDeclared);
bool splitStateArrays(core::Graph& graph, const StateOptions& options, StateStats& stats, std::size_t threads = 1);
bool optimizeStateDeclarations(core::Graph& graph, std::size_t threads,
                               const StateOptions& options, bool preserveRounds, StateStats& stats);
std::unordered_set<core::ValueId, core::ValueIdHash> externalPortValues(const core::Graph& graph);
std::vector<std::string> verifyGraph(const core::Graph& graph, std::size_t threads);
void writeCheckpoint(const core::Design& design, std::vector<std::string> tops,
                     const std::filesystem::path& path);

std::unique_ptr<core::Pass> makeSimplifyPass(std::string_view name,
                                           std::span<const std::string_view> arguments,
                                           std::string& error);

} // namespace wolvrix::lib::transform::simplify

#endif
