#ifndef WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_HPP

#include "core/transform.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <filesystem>
#include <thread>

namespace wolvrix::lib::transform::simplify {
enum class PowerUp { Default, Uninitialized, ResidualX };
bool projectTwoState(core::Graph& graph, std::size_t threads);
bool mapFourState(core::Graph& graph, std::string_view variant = {}, PowerUp powerUp = PowerUp::Default,
                  bool packedLogic = false, std::size_t threads = 1);

inline constexpr auto fixedPoint = static_cast<core::OperationKind>(0x10020);
inline constexpr std::string_view sourceAttr = "grhsim.simplify.source";
inline constexpr std::string_view regionAttr = "grhsim.simplify.region";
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
    // On wide SMT hosts let faster workers pick up additional contiguous blocks.
    const auto blocks = workers > 16 && count / workers >= 4096 ? workers * 16 : workers;
    std::atomic<std::size_t> next{workers};
    std::vector<std::exception_ptr> failures(blocks);
    {
        std::vector<std::jthread> pool;
        pool.reserve(workers - 1);
        const auto run = [&, options = core::GenerationScope::current()](std::size_t worker) {
            const core::GenerationScope scope(options);
            for (auto block = worker; block < blocks; block = next.fetch_add(1, std::memory_order_relaxed)) {
                const auto start = block * (count / blocks) + std::min(block, count % blocks);
                const auto end = start + count / blocks + (block < count % blocks ? 1 : 0);
                try {
                    for (std::size_t i = start; i < end; ++i)
                        body(i);
                } catch (...) {
                    failures[block] = std::current_exception();
                }
                if (blocks == workers)
                    break;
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
std::vector<std::vector<core::OperationId>> cyclicComponents(const core::Graph& graph, std::size_t threads);
bool normalizeGraph(core::Graph& graph, std::size_t threads);
std::string verifyFixedPoint(const core::Graph& graph, core::OperationId operation);

bool eliminateDeadCode(core::Graph& graph, std::size_t threads, bool requireDeadOperation = false, bool keepDeclared = true);
bool reclaimStateOperands(core::Graph& graph, std::vector<core::ValueId> pending, bool keepDeclared = true);
bool eliminateGraph(core::Graph& graph, std::size_t threads, bool requireDeadOperation, bool keepDeclared = true);
bool shareGraph(core::Graph& graph, std::size_t threads, bool keepDeclared = true);
std::size_t shareModuleTemporaries(core::Graph& graph);
bool simplifyCombinationalLeaf(core::Graph& graph);
bool cheapenGraph(core::Graph& graph, std::size_t threads, bool keepDeclared = true);
enum class WordMatchSharing : uint8_t {
    Global,
    Region,
    Private,
};

struct WordMatchOptions {
    bool enabled = false;
    WordMatchSharing sharing = WordMatchSharing::Region;
    bool concatReduce = false;
    bool prefixFactor = false;
    bool andLift = true;
    bool cubeMin = true;
    bool boundarySafe = false;
};

struct CanonicalOptions {
    bool balanceMux = false;
};

struct P8FactorOptions {
    std::size_t minProducts = 32;
    std::size_t maxProducts = 1024;
    std::size_t minSavingPercent = 20;
    std::size_t minNetRemoved = 16;
};

struct P8IntervalOptions {
    bool unitIntervals = true;
    bool modularRanges = false;
    bool preserveHistogram = true;
};

struct P8BooleanOptions {
    bool compositeImplication = true;
    bool knownNonzero = true;
    bool muxFactor = true;
    bool resub6 = true;
    bool nestedMux = true;
    bool bitMask = true;
};

struct HistogramIntervalBin {
    core::OperationId andOp{};
    core::ValueId predicate{};
    uint64_t lower = 0;
    uint64_t upper = 0;
    int32_t width = 0;
};

struct HistogramPredicateGroup {
    core::ValueId input{};
    std::vector<HistogramIntervalBin> bins;
};

std::vector<HistogramPredicateGroup> collectHistogramPredicateGroups(const core::Graph& graph);

bool canonicalizeGraph(core::Graph& graph, std::size_t threads, bool keepDeclared = true,
                       const CanonicalOptions& options = {});
bool packDecoderTables(core::Graph& graph, std::size_t threads, bool keepDeclared);
std::vector<uint8_t> protectedAssemblyOps(const core::Graph& graph);
bool rewriteExtendedAssemblies(core::Graph& graph, std::size_t threads, bool keepDeclared = true, bool columns = false);
bool eliminateExclusivePriorityMasks(core::Graph& graph, std::size_t threads, bool keepDeclared = true);
bool rewriteWordMatches(core::Graph& graph, std::size_t threads, bool keepDeclared = true,
                        const WordMatchOptions& options = {});
bool factorPredicateRectangles(core::Graph& graph, std::size_t threads, bool keepDeclared = true,
                               const P8FactorOptions& options = {});
bool simplifyUnsignedIntervals(core::Graph& graph, std::size_t threads, bool keepDeclared = true,
                               const P8IntervalOptions& options = {});
bool simplifyP8Boolean(core::Graph& graph, std::size_t threads, bool keepDeclared = true,
                       const P8BooleanOptions& options = {});

struct P8HoldOptions {
    bool h1 = true;
    bool h23 = true;
    bool preserveHistogram = true;
    bool wideOnly = false;
    bool skipPerf = true;
    uint32_t maxOverrides = 3;
};

struct P8SliceOptions {
    bool fullReassembly = true;
    bool partialRunFusion = true;
    bool sliceCollapse = true;
};

bool simplifySparseHolds(core::Graph& graph, std::size_t threads, bool keepDeclared = true,
                         const P8HoldOptions& options = {});
bool simplifySliceReassembly(core::Graph& graph, std::size_t threads, bool keepDeclared = true,
                             const P8SliceOptions& options = {});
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
    bool bitplanes = false;
    bool keepDeclared = true;
    bool unreadPairs = false;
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
    int64_t unreadPairs = 0;
};
inline constexpr std::string_view writeGroupAttr = "grhsim.simplify.state.write-group";
bool isAlwaysEnabled(const core::Graph& graph, core::ValueId enable);
bool optimizeStateWrites(core::Graph& graph, std::size_t threads,
                         const StateOptions& options, bool preserveRounds, StateStats& stats);
bool foldClockGates(core::Graph& graph, const StateOptions& options, StateStats& stats);
bool packNarrowStates(core::Graph& graph, std::size_t threads, bool keepDeclared, bool planes = false);
bool transposeBitPlanes(core::Graph& graph, std::size_t threads, bool keepDeclared);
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
