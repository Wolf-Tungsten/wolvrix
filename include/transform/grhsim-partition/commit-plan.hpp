#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_COMMIT_PLAN_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_COMMIT_PLAN_HPP

#include "core/attributes.hpp"
#include "core/wolvrix.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/mtask.hpp"
#include "transform/grhsim-partition/partition.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform::partition {

// Native scalar storage width class for owner-local distributed sparse commit (P3C).
enum class SparseScalarWidth : uint8_t {
    U8 = 0,
    U16 = 1,
    U32 = 2,
    U64 = 3,
};

constexpr std::size_t sparseScalarWidthBytes(SparseScalarWidth w) noexcept {
    switch (w) {
    case SparseScalarWidth::U8: return 1;
    case SparseScalarWidth::U16: return 2;
    case SparseScalarWidth::U32: return 4;
    case SparseScalarWidth::U64: return 8;
    }
    return 8;
}

inline SparseScalarWidth classifySparseScalarWidth(int64_t bitWidth) noexcept {
    if (bitWidth <= 8) return SparseScalarWidth::U8;
    if (bitWidth <= 16) return SparseScalarWidth::U16;
    if (bitWidth <= 32) return SparseScalarWidth::U32;
    return SparseScalarWidth::U64;
}

// Certified single-writer native scalar state handled by P3C owner-local sparse commit.
// Every state NOT listed here stays on the existing ordered `shape.nba` path (disjoint partition).
struct SparseCommitState {
    std::size_t stateIndex = 0;           // Index into Schedule::states.
    core::OperationId declaration{};      // grh::op::registerDecl.
    core::OperationId writeOp{};          // Single peeled NBA write op.
    SparseScalarWidth widthClass = SparseScalarWidth::U64;
    uint32_t bitWidth = 1;                // Exact logical bit width (1..64).
    uint32_t ownerLane = 0;               // Assigned worker lane (pinned via anchorTask.fixedWorker).
    uint32_t ownerCcd = 0;                // ownerLane / coresPerCcd.
    uint32_t anchorTask = UINT32_MAX;     // Certified Fast MTask::id dominating all writeOp operands.
    uint32_t slotInOwner = 0;             // Dense per-owner bit index (word = slot/64, bit = slot%64).
    uint32_t nextPoolIndex = 0;           // Dense index into typed candidate buffer grh_next_u{8,16,32,64}.
    bool allowChangeFilter = true;        // Safe to guard staging with (v != current_canonical_value).
    bool inlineCommitLegal = false;       // Certified: all readers strictly precede anchorTask in MTaskOrder.

    bool operator==(const SparseCommitState&) const = default;
};

struct OwnerSparseSlice {
    uint32_t lane = 0;
    uint32_t ccd = 0;
    uint32_t stateBegin = 0;              // Start index in SparseCommitPlan::states.
    uint32_t stateCount = 0;              // Number of sparse states owned by this lane.
    uint32_t dirtyWords = 0;              // ceil(stateCount / 64), padded to cache line per owner.

    bool operator==(const OwnerSparseSlice&) const = default;
};

struct SparseCommitOptions {
    bool enabled = true;                  // GRHSIM_SPARSE_NBA=1|0
    bool changeFilter = true;             // GRHSIM_SPARSE_NBA_CHANGE_FILTER=1|0
    bool dynamicMask = true;              // GRHSIM_DYNAMIC_NBA_MASK=1|0
    bool inlineCommit = false;            // GRHSIM_INLINE_NBA=0|1 (default 0: quiescent Phase-2 commit)
    std::size_t maxStates = 4096;         // Hard payload cap (<= 35.25 KiB scratch+dirty at 4096 states).
};

inline SparseCommitOptions resolveSparseCommitOptions(SparseCommitOptions options = {}) {
    auto readBool = [](const char* name, bool& dst) {
        if (const auto* v = std::getenv(name); v && v[0] != '\0') {
            const std::string_view sv(v);
            if (sv == "0" || sv == "false" || sv == "off") dst = false;
            else if (sv == "1" || sv == "true" || sv == "on") dst = true;
        }
    };
    readBool("GRHSIM_SPARSE_NBA", options.enabled);
    readBool("GRHSIM_SPARSE_NBA_CHANGE_FILTER", options.changeFilter);
    readBool("GRHSIM_DYNAMIC_NBA_MASK", options.dynamicMask);
    readBool("GRHSIM_INLINE_NBA", options.inlineCommit);
    return options;
}

// Pure POD plan exchanged between Module C (`grhsim-partition`) and Module D (`grhsim-emit`).
struct SparseCommitPlan {
    bool enabled = false;
    bool dynamicMaskEnabled = false;
    bool changeFilterEnabled = false;
    bool inlineCommitEnabled = false;
    std::size_t simThreads = 1;
    std::size_t numCcds = 1;
    std::size_t coresPerCcd = 1;
    core::ValueId fireValue{};                      // Certified single canonical Fast clock fire value (must match every state's args[0]).
    std::vector<SparseCommitState> states;          // Sorted by (ownerLane, widthClass, stateIndex).
    std::vector<OwnerSparseSlice> owners;           // Indexed by worker lane [0..simThreads-1].
    std::vector<uint8_t> isSparseState;             // Indexed by Schedule::states index (0 = legacy NBA).
    std::vector<uint8_t> fixedWorkers;              // Indexed by MTask::id (1 = anchor task pinned to thread).
    std::array<uint32_t, 4> nextPoolCounts{};       // Counts per SparseScalarWidth {U8, U16, U32, U64}.
    std::size_t totalScratchBytes = 0;              // Sum of typed candidate pool bytes.
    std::size_t totalDirtyBytes = 0;                // Cache-line-aligned per-owner dirty bitset bytes.
    std::size_t fallbackMultiWriter = 0;
    std::size_t fallbackNonScalar = 0;
    std::size_t fallbackNoAnchor = 0;

    bool empty() const noexcept { return states.empty(); }
};

namespace detail {

inline bool isSparseScalarStateDecl(const core::Graph& graph, core::OperationId decl,
                                    uint32_t& outBitWidth) {
    if (!decl || graph.opKind(decl) != dialect::grh::op::registerDecl)
        return false;
    const auto type = dialect::grh::stateLogicalType(graph, decl);
    if (type.kind != core::ValueType::Logic || type.domain != core::LogicDomain::TwoState)
        return false;
    if (!type.shape.empty())
        return false;
    if (type.width < 1 || type.width > 64)
        return false;
    outBitWidth = static_cast<uint32_t>(type.width);
    return true;
}

inline core::ValueId findDominantClockFireValue(const core::Graph& graph, const Schedule& schedule) {
    std::unordered_map<uint32_t, std::pair<std::size_t, core::ValueId>> fireCounts;
    std::size_t totalWrites = 0;
    auto tallyOp = [&](core::OperationId op) {
        if (!op) return;
        const auto kind = graph.opKind(op);
        if (!isWrite(kind) || kind == dialect::grhsim::op::latchWritePort)
            return;
        const auto args = graph.opOperands(op);
        if (!args.empty() && args[0]) {
            auto& entry = fireCounts[args[0].index];
            ++entry.first;
            entry.second = args[0];
            ++totalWrites;
        }
    };
    for (const auto& st : schedule.states) {
        if (!st.declaration || graph.opKind(st.declaration) != dialect::grh::op::registerDecl)
            continue;
        for (auto w : st.writers) {
            if (w >= schedule.nodes.size()) continue;
            for (auto op : schedule.nodes[w].members)
                if (op && isWrite(graph.opKind(op)) && stateDeclaration(graph, op) == st.declaration)
                    tallyOp(op);
        }
        for (auto op : st.nba)
            tallyOp(op);
    }
    if (totalWrites == 0)
        return {};
    core::ValueId domVal{};
    std::size_t domCnt = 0;
    for (const auto& [valIdx, info] : fireCounts) {
        if (info.first > domCnt || (info.first == domCnt && (!domVal || valIdx < domVal.index))) {
            domCnt = info.first;
            domVal = info.second;
        }
    }
    // Require either a unanimous single clock fire value across the design, or a >=50% dominant
    // clock fire value on large designs (>=64 writes). Never allow arbitrary mixed clocks!
    if (fireCounts.size() == 1 || (totalWrites >= 64 && domCnt * 2 >= totalWrites))
        return domVal;
    return {};
}

} // namespace detail

// Build a certified, deterministic owner-local sparse scalar commit plan from a finalized Schedule.
// Guarantees:
//  - Strictly OFF on single-CCD (`cacheGroups <= 1`, e.g. 8T `1x8`) unless `forceSingleCcd` is true.
//  - Disjoint from legacy `shape.nba`: only single-writer native 2-state scalar `registerDecl` <= 64b
//    not in `schedule.demand->writers` and with a certified Fast MTask anchor dominating all writer
//    operands are promoted; all other NBA states remain untouched on legacy `shape.nba`.
inline SparseCommitPlan buildSparseCommitPlan(const core::Graph& graph, const Schedule& schedule,
                                              SparseCommitOptions baseOptions = {},
                                              bool forceSingleCcd = false) {
    const auto options = resolveSparseCommitOptions(baseOptions);
    SparseCommitPlan plan;
    plan.simThreads = schedule.simThreads;
    plan.isSparseState.assign(schedule.states.size(), 0);
    if (!options.enabled || schedule.stateCut || !schedule.mtasks || schedule.mtasks->tasks.empty() || schedule.states.empty())
        return plan;

    const auto& tasks = schedule.mtasks->tasks;
    plan.fixedWorkers.assign(tasks.size(), 0);
    const std::size_t threads = schedule.simThreads;
    const std::size_t numCcds = schedule.cacheGroups > 1
        ? schedule.cacheGroups
        : ((threads >= 16 && threads % 8 == 0) ? threads / 8 : 1);
    if (!forceSingleCcd && numCcds < 2)
        return plan;

    plan.enabled = true;
    plan.dynamicMaskEnabled = options.dynamicMask;
    plan.changeFilterEnabled = options.changeFilter;
    plan.inlineCommitEnabled = options.inlineCommit;
    plan.numCcds = numCcds;
    plan.coresPerCcd = std::max<std::size_t>(1, threads / numCcds);
    plan.owners.resize(threads);
    for (std::size_t t = 0; t < threads; ++t) {
        plan.owners[t].lane = static_cast<uint32_t>(t);
        plan.owners[t].ccd = static_cast<uint32_t>(std::min<std::size_t>(numCcds - 1, t / plan.coresPerCcd));
    }

    // Collect demand-bank writers (excluded from sparse commit).
    std::unordered_set<core::OperationId, core::OperationIdHash> demandWriters;
    if (schedule.demand) {
        demandWriters.reserve(schedule.demand->writers.size() * 2 + 1);
        for (auto op : schedule.demand->writers)
            demandWriters.insert(op);
    }

    // Map each Compute NodeId and OperationId -> owning MTask::id.
    const std::size_t numTasks = tasks.size();
    std::vector<uint32_t> nodeToTask(schedule.nodes.size(), UINT32_MAX);
    std::vector<uint8_t> isFastTask(numTasks, 0);
    for (std::size_t ti = 0; ti < numTasks; ++ti) {
        const auto& task = tasks[ti];
        bool allFast = !task.hasTop && task.slotCount > 0;
        for (auto node : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount)) {
            if (node < nodeToTask.size())
                nodeToTask[node] = static_cast<uint32_t>(ti);
            if (node < schedule.nodes.size() && schedule.nodes[node].snEvent &&
                schedule.nodes[node].snEvent->kind == EventKind::Top)
                allFast = false;
        }
        isFastTask[ti] = allFast ? 1u : 0u;
    }

    std::size_t maxOpIndex = 0;
    for (auto op : graph.operations())
        maxOpIndex = std::max<std::size_t>(maxOpIndex, op.index);
    std::vector<uint32_t> opToTask(maxOpIndex + 1, UINT32_MAX);
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        const uint32_t tid = nodeToTask[node];
        if (tid == UINT32_MAX) continue;
        for (auto op : schedule.nodes[node].members)
            if (op.index < opToTask.size())
                opToTask[op.index] = tid;
    }

    // Exact reachability matrix on the full Fast-mode MTask DAG (which includes Top/Sparse tasks
    // at their topological slots) so operand producers in Top tasks (e.g. Task 0) can feed a
    // certified non-Top Fast anchor task `a_s`.
    std::vector<bool> keepAll(numTasks, true);
    const auto allPreds = projectMTaskPredecessors(graph, schedule, keepAll);
    MTaskOrder allOrder;
    allOrder.include(allPreds, keepAll);

    // Precompute bitset ancestors for O(W) common-descendant anchor lookup when operands span >1 tasks.
    const std::size_t words = (numTasks + 63) / 64;
    std::vector<uint64_t> ancBits(numTasks * words, 0);
    for (std::size_t t = 0; t < numTasks; ++t) {
        auto* row = ancBits.data() + t * words;
        row[t / 64] |= uint64_t{1} << (t % 64);
        for (auto p : allPreds[t]) {
            const auto* prow = ancBits.data() + p * words;
            for (std::size_t w = 0; w < words; ++w)
                row[w] |= prow[w];
        }
    }
    auto taskReaches = [&](uint32_t src, uint32_t dst) noexcept -> bool {
        if (src == dst) return true;
        if (src >= numTasks || dst >= numTasks) return false;
        return ((ancBits[static_cast<std::size_t>(dst) * words + (src / 64)] >> (src % 64)) & 1u) != 0;
    };

    const core::ValueId domFire = detail::findDominantClockFireValue(graph, schedule);
    plan.fireValue = domFire;
    if (!domFire)
        return plan;
    std::vector<uint32_t> prodTasks;
    std::vector<std::size_t> ccdVotes(numCcds, 0);

    for (std::size_t s = 0; s < schedule.states.size(); ++s) {
        if (plan.states.size() >= options.maxStates)
            break;
        const auto& st = schedule.states[s];
        if (st.nba.empty())
            continue;
        // Strict single-writer invariant: all original writers peeled, exactly 1 write op.
        if (!st.writers.empty() || st.nba.size() != 1) {
            ++plan.fallbackMultiWriter;
            continue;
        }
        const auto writeOp = st.nba.front();
        if (!writeOp) {
            ++plan.fallbackNonScalar;
            continue;
        }
        const auto wKind = graph.opKind(writeOp);
        if (!isWrite(wKind) || wKind == dialect::grhsim::op::latchWritePort ||
            demandWriters.contains(writeOp)) {
            ++plan.fallbackNonScalar;
            continue;
        }
        uint32_t bitWidth = 0;
        if (!detail::isSparseScalarStateDecl(graph, st.declaration, bitWidth)) {
            ++plan.fallbackNonScalar;
            continue;
        }
        const auto args = graph.opOperands(writeOp);
        if (args.empty() || args[0] != domFire) {
            ++plan.fallbackNonScalar;
            continue;
        }

        // Collect all Compute MTask producers of writeOp's operands.
        prodTasks.clear();
        for (auto val : args) {
            const auto def = graph.valueDef(val);
            if (!def || def.index >= opToTask.size()) continue;
            const uint32_t pt = opToTask[def.index];
            if (pt == UINT32_MAX) continue;
            prodTasks.push_back(pt);
        }
        std::ranges::sort(prodTasks);
        prodTasks.erase(std::unique(prodTasks.begin(), prodTasks.end()), prodTasks.end());

        // Find certified non-Top Fast anchor task `a_s` dominating every operand producer in `prodTasks`.
        uint32_t anchor = UINT32_MAX;
        if (prodTasks.empty()) {
            // Constant/event-only operands: pick first non-Top Fast task on majority reader CCD.
            std::ranges::fill(ccdVotes, 0);
            for (auto r : st.readers) {
                if (r < nodeToTask.size() && nodeToTask[r] != UINT32_MAX) {
                    const uint32_t rc = static_cast<uint32_t>(
                        std::min<std::size_t>(numCcds - 1, tasks[nodeToTask[r]].thread / plan.coresPerCcd));
                    ++ccdVotes[rc];
                }
            }
            uint32_t bestCcd = 0;
            for (std::size_t c = 1; c < numCcds; ++c)
                if (ccdVotes[c] > ccdVotes[bestCcd]) bestCcd = static_cast<uint32_t>(c);
            for (std::size_t t = 0; t < numTasks; ++t) {
                if (!isFastTask[t]) continue;
                const uint32_t tc = static_cast<uint32_t>(
                    std::min<std::size_t>(numCcds - 1, tasks[t].thread / plan.coresPerCcd));
                if (tc == bestCcd) { anchor = static_cast<uint32_t>(t); break; }
            }
            if (anchor == UINT32_MAX) {
                for (std::size_t t = 0; t < numTasks; ++t)
                    if (isFastTask[t]) { anchor = static_cast<uint32_t>(t); break; }
            }
        } else {
            // Fast path: check if max(prodTasks) itself is non-Top Fast and dominates all other producers.
            const uint32_t maxP = prodTasks.back();
            bool maxDominates = isFastTask[maxP] != 0;
            for (auto p : prodTasks) {
                if (!maxDominates) break;
                if (!taskReaches(p, maxP)) { maxDominates = false; break; }
            }
            if (maxDominates) {
                anchor = maxP;
            } else {
                // Search earliest non-Top Fast common descendant t > maxP dominating all prodTasks,
                // preferring the majority-producer CCD for L3 locality.
                std::ranges::fill(ccdVotes, 0);
                for (auto p : prodTasks) {
                    const uint32_t pc = static_cast<uint32_t>(
                        std::min<std::size_t>(numCcds - 1, tasks[p].thread / plan.coresPerCcd));
                    ++ccdVotes[pc];
                }
                uint32_t prefCcd = 0;
                for (std::size_t c = 1; c < numCcds; ++c)
                    if (ccdVotes[c] > ccdVotes[prefCcd]) prefCcd = static_cast<uint32_t>(c);
                uint32_t fallbackAnchor = UINT32_MAX;
                for (std::size_t t = static_cast<std::size_t>(maxP) + 1; t < numTasks; ++t) {
                    if (!isFastTask[t]) continue;
                    bool domAll = true;
                    for (auto p : prodTasks) {
                        if (!taskReaches(p, static_cast<uint32_t>(t))) { domAll = false; break; }
                    }
                    if (!domAll) continue;
                    const uint32_t tc = static_cast<uint32_t>(
                        std::min<std::size_t>(numCcds - 1, tasks[t].thread / plan.coresPerCcd));
                    if (tc == prefCcd) {
                        anchor = static_cast<uint32_t>(t);
                        break;
                    }
                    if (fallbackAnchor == UINT32_MAX)
                        fallbackAnchor = static_cast<uint32_t>(t);
                }
                if (anchor == UINT32_MAX)
                    anchor = fallbackAnchor;
            }
        }
        if (anchor == UINT32_MAX) {
            ++plan.fallbackNoAnchor;
            continue;
        }

        // Certify optional inline-commit legality (Class A/B: all readers strictly precede anchor).
        bool inlineOk = !st.readers.empty();
        for (auto r : st.readers) {
            if (r >= nodeToTask.size()) { inlineOk = false; break; }
            const uint32_t rt = nodeToTask[r];
            if (rt == UINT32_MAX || rt >= anchor || !allOrder.ordered(rt, anchor)) {
                inlineOk = false;
                break;
            }
        }

        const uint32_t ownerLane = tasks[anchor].thread < threads ? tasks[anchor].thread : 0u;
        const uint32_t ownerCcd = static_cast<uint32_t>(
            std::min<std::size_t>(numCcds - 1, ownerLane / plan.coresPerCcd));

        SparseCommitState entry;
        entry.stateIndex = s;
        entry.declaration = st.declaration;
        entry.writeOp = writeOp;
        entry.widthClass = classifySparseScalarWidth(bitWidth);
        entry.bitWidth = bitWidth;
        entry.ownerLane = ownerLane;
        entry.ownerCcd = ownerCcd;
        entry.anchorTask = anchor;
        entry.allowChangeFilter = options.changeFilter;
        entry.inlineCommitLegal = inlineOk;
        plan.states.push_back(entry);
        plan.isSparseState[s] = 1u;
        plan.fixedWorkers[anchor] = 1u;
    }

    // Group states canonically by (ownerLane, widthClass, stateIndex) for 64B-padded per-owner runs.
    std::ranges::sort(plan.states, [](const SparseCommitState& a, const SparseCommitState& b) {
        return std::tuple{a.ownerLane, static_cast<uint8_t>(a.widthClass), a.stateIndex} <
               std::tuple{b.ownerLane, static_cast<uint8_t>(b.widthClass), b.stateIndex};
    });

    // Assign dense per-owner dirty bit slots and dense per-width candidate pool indices.
    for (std::size_t i = 0; i < plan.states.size(); ++i) {
        auto& st = plan.states[i];
        auto& slice = plan.owners[st.ownerLane];
        if (slice.stateCount == 0)
            slice.stateBegin = static_cast<uint32_t>(i);
        st.slotInOwner = slice.stateCount++;
        const auto wIdx = static_cast<std::size_t>(st.widthClass);
        st.nextPoolIndex = plan.nextPoolCounts[wIdx]++;
    }
    for (std::size_t w = 0; w < 4; ++w)
        plan.totalScratchBytes += static_cast<std::size_t>(plan.nextPoolCounts[w]) *
                                  sparseScalarWidthBytes(static_cast<SparseScalarWidth>(w));
    for (auto& slice : plan.owners) {
        slice.dirtyWords = (slice.stateCount + 63u) / 64u;
        if (slice.dirtyWords > 0) {
            const std::size_t rawBytes = static_cast<std::size_t>(slice.dirtyWords) * sizeof(uint64_t);
            plan.totalDirtyBytes += ((rawBytes + 63u) / 64u) * 64u;
        }
    }
    return plan;
}

// Mark certified anchor MTasks with `fixedWorker = true` on `schedule.mtasks` so
// `ComputePlan::schedule()` preserves owner-lane locality.
inline void applySparseCommitAnchors(Schedule& schedule, const SparseCommitPlan& plan) {
    if (!schedule.mtasks || plan.fixedWorkers.size() != schedule.mtasks->tasks.size())
        return;
    for (std::size_t i = 0; i < plan.fixedWorkers.size(); ++i)
        if (plan.fixedWorkers[i])
            schedule.mtasks->tasks[i].fixedWorker = true;
}

// Independent verifier for Module D (`verify-plan.cpp`) and unit tests.
inline bool verifySparseCommitPlan(const core::Graph& graph, const Schedule& schedule,
                                   const SparseCommitPlan& plan, std::string* error = nullptr) {
    auto fail = [&](std::string msg) {
        if (error) *error = std::move(msg);
        return false;
    };
    if (!plan.enabled)
        return true;
    if (schedule.stateCut)
        return fail("SparseCommitPlan enabled with StateCut");
    if (!schedule.mtasks)
        return fail("SparseCommitPlan enabled without MTaskSchedule");
    const auto& tasks = schedule.mtasks->tasks;
    if (plan.isSparseState.size() != schedule.states.size())
        return fail("SparseCommitPlan::isSparseState size mismatch");
    if (plan.owners.size() != schedule.simThreads)
        return fail("SparseCommitPlan::owners size mismatch");
    if (plan.fixedWorkers.size() != tasks.size())
        return fail("SparseCommitPlan::fixedWorkers size mismatch");

    std::vector<uint8_t> seenState(schedule.states.size(), 0);
    std::vector<bool> keepFast(tasks.size(), false);
    std::vector<bool> keepAll(tasks.size(), true);
    std::vector<uint32_t> nodeToTask(schedule.nodes.size(), UINT32_MAX);
    for (std::size_t ti = 0; ti < tasks.size(); ++ti) {
        bool allFast = !tasks[ti].hasTop && tasks[ti].slotCount > 0;
        for (auto node : std::span(schedule.compute).subspan(tasks[ti].slotBegin, tasks[ti].slotCount)) {
            if (node < nodeToTask.size()) nodeToTask[node] = static_cast<uint32_t>(ti);
            if (node < schedule.nodes.size() && schedule.nodes[node].snEvent &&
                schedule.nodes[node].snEvent->kind == EventKind::Top)
                allFast = false;
        }
        keepFast[ti] = allFast;
    }
    const auto allPreds = projectMTaskPredecessors(graph, schedule, keepAll);
    MTaskOrder allOrder;
    allOrder.include(allPreds, keepAll);

    std::size_t maxOpIndex = 0;
    for (auto op : graph.operations())
        maxOpIndex = std::max<std::size_t>(maxOpIndex, op.index);
    std::vector<uint32_t> opToTask(maxOpIndex + 1, UINT32_MAX);
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        if (nodeToTask[node] == UINT32_MAX) continue;
        for (auto op : schedule.nodes[node].members)
            if (op.index < opToTask.size()) opToTask[op.index] = nodeToTask[node];
    }

    if (!plan.states.empty() && !plan.fireValue)
        return fail("SparseCommitPlan has sparse states without certified fireValue");
    for (const auto& entry : plan.states) {
        if (entry.stateIndex >= schedule.states.size())
            return fail("SparseCommitState stateIndex out of range");
        if (seenState[entry.stateIndex]++)
            return fail("Duplicate stateIndex in SparseCommitPlan");
        if (!plan.isSparseState[entry.stateIndex])
            return fail("isSparseState bitmap inconsistent with states vector");
        const auto& st = schedule.states[entry.stateIndex];
        if (!st.writers.empty() || st.nba.size() != 1 || st.nba.front() != entry.writeOp)
            return fail("SparseCommitState is not a single-writer peeled NBA state");
        const auto wArgs = graph.opOperands(entry.writeOp);
        if (wArgs.empty() || wArgs[0] != plan.fireValue)
            return fail("SparseCommitState writeOp fire operand does not match certified plan.fireValue");
        uint32_t bw = 0;
        if (!detail::isSparseScalarStateDecl(graph, entry.declaration, bw) || bw != entry.bitWidth)
            return fail("SparseCommitState declaration is not a native <=64b 2-state scalar");
        if (entry.anchorTask >= tasks.size() || !keepFast[entry.anchorTask])
            return fail("SparseCommitState anchorTask is not a valid Fast MTask");
        if (tasks[entry.anchorTask].thread != entry.ownerLane)
            return fail("SparseCommitState ownerLane does not match anchorTask.thread");
        if (!plan.fixedWorkers[entry.anchorTask])
            return fail("SparseCommitState anchorTask missing fixedWorkers pin");
        for (auto val : wArgs) {
            const auto def = graph.valueDef(val);
            if (!def || def.index >= opToTask.size()) continue;
            const uint32_t pt = opToTask[def.index];
            if (pt == UINT32_MAX) continue;
            if (pt > entry.anchorTask || (pt != entry.anchorTask && !allOrder.ordered(pt, entry.anchorTask)))
                return fail("SparseCommitState anchorTask does not dominate writeOp operand producer");
        }
        if (entry.inlineCommitLegal) {
            for (auto r : st.readers) {
                if (r >= nodeToTask.size())
                    return fail("Inline-legal SparseCommitState has out-of-range reader");
                const uint32_t rt = nodeToTask[r];
                if (rt == UINT32_MAX || rt >= entry.anchorTask ||
                    !allOrder.ordered(rt, entry.anchorTask))
                    return fail("Inline-legal SparseCommitState reader does not strictly precede anchorTask");
            }
        }
    }
    for (std::size_t s = 0; s < schedule.states.size(); ++s)
        if (plan.isSparseState[s] && !seenState[s])
            return fail("isSparseState marks state missing from states vector");
    return true;
}

} // namespace wolvrix::lib::transform::partition

#endif
