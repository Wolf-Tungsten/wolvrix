#include "core/generation_options.hpp"
#include "transform/grhsim-partition/shape.hpp"
#include "transform/grhsim-partition/skeleton.hpp"
#include "transform/grhsim-partition/agenda.hpp"
#include "transform/grhsim-partition/events.hpp"
#include "transform/grhsim-partition/commit-plan.hpp"
#include "transform/grhsim-partition/war-policy.hpp"
#include "transform/grhsim-guide/hot-classification.hpp"
#include "transform/grhsim-progsynth/decode-dictionary.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "../constant_index.hpp"
#include "../grhsim-simplify/local-rules.hpp"
#include "../grhsim-emit/shape-internal.hpp"
#include "shape-decisions.hpp"
#include "structure.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <numeric>
#include <stdexcept>
#include <tuple>

namespace wolvrix::lib::transform::partition {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;
using namespace emit::shape_detail;
using emit::ActivityPlan;
using emit::DecodeShape;
using emit::Shape;
using emit::Statement;
using emit::activityWordBits;
using emit::inlineActivityWords;
using emit::inlineReadLanes;

// Keep the logical declaration and dump order independent of physical addresses.
std::vector<std::uint32_t> planNbaOwnerThreads(const core::Graph& graph, const Schedule& schedule) {
    if (!schedule.mtasks || schedule.states.empty()) return {};
    const auto threads = schedule.simThreads;
    const std::size_t numCcds = std::max<std::size_t>(1, schedule.cacheGroups);
    const std::size_t coresPerCcd = std::max<std::size_t>(1, threads / numCcds);
    std::vector<std::uint32_t> nodeCcd(schedule.nodes.size(), 0);
    for (const auto& task : schedule.mtasks->tasks) {
        const std::uint32_t ccd = static_cast<std::uint32_t>(std::min<std::size_t>(numCcds - 1, task.thread / coresPerCcd));
        for (auto node : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
            nodeCcd[node] = ccd;
    }
    std::size_t maxOpIndex = 0;
    for (auto op : graph.operations())
        maxOpIndex = std::max<std::size_t>(maxOpIndex, op.index);
    std::vector<std::uint32_t> opCcd(maxOpIndex + 1, UINT32_MAX);
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        for (auto op : schedule.nodes[node].members)
            if (op.index < opCcd.size()) opCcd[op.index] = nodeCcd[node];
    }

    std::size_t totalNbaStates = 0;
    for (const auto& state : schedule.states)
        if (!state.nba.empty()) ++totalNbaStates;
    if (totalNbaStates == 0) return {};

    // Wave 13 P2-B (Astra §4.2 Finding D): Under Hierarchical StateCut, always place
    // LocalNba commits on their authoritative StateCut owner lane inside the owning island
    // instead of CCD-0 compact packing or generic affinity voting.
    if (schedule.stateCut && schedule.stateCut->hierarchical) {
        std::vector<std::uint32_t> owners(schedule.states.size(), UINT32_MAX);
        for (std::size_t i = 0; i < schedule.states.size(); ++i) {
            if (!schedule.states[i].nba.empty())
                owners[i] = hierLocalNbaOwnerLane(schedule, i);
        }
        return owners;
    }

    const auto placement = resolveCommitPlacementMode();
    const bool forceSerialLane0 = placement == CommitPlacementMode::Serial;
    const bool packSingleCcd = forceSerialLane0 ||
        (numCcds > 1 && (placement == CommitPlacementMode::CompactCcd0 ||
                         (placement == CommitPlacementMode::Auto && totalNbaStates <= 2048)));

    std::vector<std::uint32_t> owners(schedule.states.size(), UINT32_MAX);
    std::vector<std::size_t> laneLoad(threads, 0);
    std::vector<std::size_t> votes(numCcds, 0);
    if (numCcds > 1 && !packSingleCcd && !forceSerialLane0) {
        const auto sparsePlan = buildSparseCommitPlan(graph, schedule);
        if (sparsePlan.enabled && !sparsePlan.empty() && verifySparseCommitPlan(graph, schedule, sparsePlan)) {
            for (const auto& entry : sparsePlan.states) {
                if (entry.stateIndex < owners.size() && entry.ownerLane < threads) {
                    owners[entry.stateIndex] = entry.ownerLane;
                    laneLoad[entry.ownerLane] += schedule.states[entry.stateIndex].nba.size();
                }
            }
        }
    }
    for (std::size_t i = 0; i < schedule.states.size(); ++i) {
        const auto& state = schedule.states[i];
        if (state.nba.empty() || owners[i] != UINT32_MAX) continue;
        if (forceSerialLane0) {
            owners[i] = 0u;
            laneLoad[0] += state.nba.size();
            continue;
        }
        std::uint32_t bestCcd = 0;
        if (numCcds > 1 && !packSingleCcd) {
            std::ranges::fill(votes, 0);
            std::size_t totalVotes = 0;
            for (auto op : state.nba) {
                for (auto val : graph.opOperands(op)) {
                    const auto def = graph.valueDef(val);
                    if (def && def.index < opCcd.size() && opCcd[def.index] != UINT32_MAX) {
                        ++votes[opCcd[def.index]];
                        ++totalVotes;
                    }
                }
            }
            for (auto reader : state.readers) {
                if (reader < nodeCcd.size()) {
                    ++votes[nodeCcd[reader]];
                    ++totalVotes;
                }
            }
            if (totalVotes > 0) {
                for (std::size_t c = 1; c < numCcds; ++c)
                    if (votes[c] > votes[bestCcd]) bestCcd = static_cast<std::uint32_t>(c);
            } else {
                std::size_t minCcdLoad = std::numeric_limits<std::size_t>::max();
                for (std::size_t c = 0; c < numCcds; ++c) {
                    std::size_t sum = 0;
                    const std::size_t cEnd = std::min(threads, (c + 1) * coresPerCcd);
                    for (std::size_t t = c * coresPerCcd; t < cEnd; ++t) sum += laneLoad[t];
                    if (sum < minCcdLoad) {
                        minCcdLoad = sum;
                        bestCcd = static_cast<std::uint32_t>(c);
                    }
                }
            }
        }
        const std::size_t tBegin = static_cast<std::size_t>(bestCcd) * coresPerCcd;
        const std::size_t tEnd = std::min(threads, tBegin + coresPerCcd);
        std::size_t bestLane = tBegin;
        for (std::size_t t = tBegin + 1; t < tEnd; ++t)
            if (laneLoad[t] < laneLoad[bestLane]) bestLane = t;
        owners[i] = static_cast<std::uint32_t>(bestLane);
        laneLoad[bestLane] += state.nba.size();
    }
    return owners;
}

static StorageOrder naturalStorageOrder(const Schedule& schedule, std::span<const std::uint32_t> nbaOwners) {
    StorageOrder order;
    order.nodes.resize(schedule.nodes.size());
    order.states.resize(schedule.states.size());
    std::iota(order.nodes.begin(), order.nodes.end(), 0);
    std::iota(order.states.begin(), order.states.end(), 0);
    if (!schedule.mtasks) {
        if (schedule.compute.empty() || schedule.compute.size() != order.nodes.size()) return order;
        order.nodes = schedule.compute;
        std::vector<std::size_t> rank(order.nodes.size());
        for (std::size_t i = 0; i < order.nodes.size(); ++i) rank.at(order.nodes[i]) = i;
        std::vector<std::size_t> touch(order.states.size(), order.nodes.size());
        for (auto i : order.states) {
            const auto& state = schedule.states[i];
            if (!state.writers.empty()) {
                touch[i] = rank.at(state.writers.back());
            } else {
                for (auto id : state.readers) touch[i] = std::min(touch[i], rank.at(id));
            }
        }
        std::ranges::stable_sort(order.states, {}, [&](auto i) { return touch[i]; });
        return order;
    }

    std::vector<std::size_t> rank(schedule.nodes.size());
    std::vector<std::size_t> offsets(schedule.simThreads + 1);
    for (const auto& task : schedule.mtasks->tasks) offsets[task.thread + 1] += task.slotCount;
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    for (const auto& task : schedule.mtasks->tasks) {
        for (auto node : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount)) {
            rank[node] = offsets[task.thread]++;
            order.nodes[rank[node]] = node;
        }
    }
    std::ranges::stable_sort(order.states, {}, [&](auto i) {
        const auto& writers = schedule.states[i].writers;
        if (!writers.empty())
            return std::pair<std::size_t, std::size_t>{0, rank[writers.back()]};
        if (i < nbaOwners.size() && nbaOwners[i] != UINT32_MAX)
            return std::pair<std::size_t, std::size_t>{1, nbaOwners[i]};
        return std::pair<std::size_t, std::size_t>{2, schedule.nodes.size()};
    });
    return order;
}
static void groupSharedStorage(const Schedule& schedule, StorageOrder& order) {
    enum class Reach { Task, Thread, Group, Shared };
    const auto cores = schedule.simThreads / schedule.cacheGroups;
    std::vector<const MTask*> owner(schedule.nodes.size());
    for (const auto& task : schedule.mtasks->tasks)
        for (const auto node : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
            owner[node] = &task;

    const auto distance = [&](NodeId producer, NodeId consumer) {
        const auto* source = owner[producer];
        const auto* target = owner[consumer];
        if (source == target) return Reach::Task;
        if (source->thread == target->thread) return Reach::Thread;
        return source->thread / cores == target->thread / cores ? Reach::Group : Reach::Shared;
    };
    std::vector<Reach> reach(order.nodes.size(), Reach::Task);
    for (const auto& boundary : schedule.boundaries) {
        if (boundary.producer == noNode) continue;
        auto& farthest = reach[boundary.producer];
        if (boundary.event || boundary.output || boundary.nba) farthest = Reach::Shared;
        for (const auto consumer : boundary.consumers)
            farthest = std::max(farthest, distance(boundary.producer, consumer));
    }
    std::ranges::stable_sort(order.nodes, {}, [&](NodeId node) {
        return std::pair{owner[node]->thread, reach[node]};
    });

    std::vector<std::pair<std::size_t, Reach>> groups(order.states.size(), {schedule.simThreads, Reach::Task});
    for (const auto index : order.states) {
        const auto& state = schedule.states[index];
        if (state.writers.empty()) continue;
        const auto producer = state.writers.back();
        auto farthest = state.nba.empty() ? Reach::Task : Reach::Shared;
        for (const auto writer : state.writers)
            farthest = std::max(farthest, distance(producer, writer));
        for (const auto reader : state.readers)
            farthest = std::max(farthest, distance(producer, reader));
        groups[index] = {owner[producer]->thread, farthest};
    }
    std::ranges::stable_sort(order.states, {}, [&](std::size_t index) { return groups[index]; });
}

// Separate a lane's private temporaries from the values it publishes
// to siblings. Group publications with the same set of remote readers.
static void groupFrozenStorage(const Schedule& schedule, StorageOrder& order) {
    const auto lanes = schedule.stateCut->lanesPerIsland;
    if (lanes < 2 || lanes > 64) return;
    std::vector<std::uint32_t> writer(order.nodes.size());
    for (const auto& task : schedule.mtasks->tasks)
        for (auto node : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
            writer[node] = task.thread;
    std::vector<std::uint64_t> readers(order.nodes.size());
    for (const auto& boundary : schedule.boundaries) {
        if (boundary.producer == noNode) continue;
        auto& mask = readers[boundary.producer];
        for (auto node : boundary.consumers)
            if (writer[node] != writer[boundary.producer])
                mask |= UINT64_C(1) << (writer[node] % lanes);
    }
    std::ranges::stable_sort(order.nodes, {}, [&](NodeId id) {
        return std::pair{writer[id], readers[id]};
    });
}

StorageOrder storageOrder(const Schedule& schedule, std::span<const std::uint32_t> nbaOwners) {
    auto order = naturalStorageOrder(schedule, nbaOwners);
    if (schedule.mtasks && schedule.simThreads > 1 && schedule.cacheGroups == 2 &&
        !schedule.stateCut && !schedule.demand)
        groupSharedStorage(schedule, order);
    std::vector<States> islandStates;
    if (schedule.stateCut) {
        const auto& cut = *schedule.stateCut;
        if (cut.hierarchical) {
            if (schedule.mtasks && schedule.mtasks->freezeSchedule) groupFrozenStorage(schedule, order);
            const std::size_t nS = schedule.states.size();
            std::vector<std::uint64_t> rMask(nS, 0);
            for (std::size_t s = 0; s < nS; ++s) {
                if (!cut.exported[s]) continue;
                std::uint64_t m = 0;
                const auto ownIsl = cut.owner[s];
                for (auto r : schedule.states[s].readers) {
                    if (r < cut.islandOfNode.size()) {
                        const auto ri = cut.islandOfNode[r];
                        if (ri != ownIsl && ri < 64) m |= std::uint64_t{1} << ri;
                    }
                }
                rMask[s] = m;
            }
            std::ranges::stable_sort(order.states, {}, [&](auto i) {
                const std::uint8_t hb = i < cut.exportHotBucket.size() ? cut.exportHotBucket[i] : 4u;
                return std::tuple{cut.transferOwner(i), !cut.exported[i], hb, rMask[i]};
            });
        } else {
            std::ranges::stable_sort(order.states, {}, [&](auto i) {
                return std::pair{cut.transferOwner(i), !cut.exported[i]};
            });
        }
    }
    if (!schedule.demand) return order;
    std::unordered_map<OperationId, size_t, OperationIdHash> ranks;
    for (auto w : schedule.demand->writers) ranks.emplace(w,ranks.size());
    auto key = [&](auto id) {
        const auto& nba = schedule.states[id].nba;
        if(nba.size()==1) if(auto it=ranks.find(nba.front());it!=ranks.end()) return it->second;
        return ranks.size();
    };
    std::ranges::stable_sort(order.states,{},key);
    return order;
}
StorageOrder storageOrder(const Schedule& schedule) {
    return storageOrder(schedule, {});
}

namespace shape_detail {

// Try a bounded set of odd multipliers. Only accept a collision-free
// table for the known keys. Arbitrary inputs still need a full key check.
std::uint64_t hashDecoderRows(std::span<const DecodeRow> rows, std::vector<std::uint32_t>& slots) {
    if (rows.size() > 512) return 0;
    const auto size = 8 * std::bit_ceil(rows.size());
    const auto shift = 64 - std::countr_zero(size);
    for (unsigned trial = 1; trial < 16; trial += 2) {
        const auto factor = trial * 0x9e3779b97f4a7c15ULL;
        slots.assign(size, 0);
        std::uint32_t ordinal = 0;
        for (const auto& row : rows) {
            auto& slot = slots[(row.constant * factor) >> shift];
            if (slot) break;
            slot = ++ordinal;
        }
        if (ordinal == rows.size()) return factor;
    }
    slots.clear();
    return 0;
}

MergedWrites planMergedWrites(const Graph& graph, const Node& node, const Shape& shape) {
    const auto& activity = shape.activity;
    if (!activity.eventTwoLayer || activity.perfCounters || activity.dynamicCounts || shape.sampling) return {};
    auto merged = planMergedWrites(graph, node, shape.segmentMaxOps);
    if (activity.transfers)
        std::erase_if(merged, [&](const auto& item) {
            const auto& logs = activity.transfers->logs;
            return logs.contains(node.members[item.second.first]);
        });
    return merged;
}

MergedWrites planMergedWrites(const Graph& graph, const Node& node, std::size_t segmentMaxOps) {
    MergedWrites writes;
    if (segmentMaxOps < 2 || node.members.size() < 2) return writes;

    std::size_t epoch = 0;
    for (std::size_t i = 0; i < node.members.size(); ++i) {
        const auto op = node.members[i];
        const auto kind = graph.opKind(op);
        if (kind == simplify::fixedPoint) return {};
        if (isWrite(kind)) {
            const auto state = stateDeclaration(graph, op);
            auto& span = writes.try_emplace(state, WriteSpan{i, i, epoch}).first->second;
            span.last = i;
            span.eligible &= span.epoch == epoch &&
                (kind == sim::op::registerWritePort || kind == sim::op::registerWriteMaskPort);
        } else if (isRead(kind)) {
            if (const auto it = writes.find(stateDeclaration(graph, op)); it != writes.end())
                it->second.eligible = false;
        } else if (!simplify::removableLocally(graph, op)) {
            ++epoch;
        }
    }
    std::erase_if(writes, [&](const auto& entry) {
        const auto& [state, span] = entry;
        if (!span.eligible || span.first == span.last || span.last - span.first >= segmentMaxOps)
            return true;
        const auto type = grh::stateLogicalType(graph, state);
        return !type.shape.empty() || type.kind != ValueType::Logic ||
               type.domain != LogicDomain::TwoState || useBitRangeWrite(type, false);
    });
    return writes;
}

void PublicationPlanner::include(const Activity::WordMask& mask, std::size_t weight) {
    if (!mask.mask) return;
    auto& [aggregate, sites] = words_[mask.word];
    aggregate.word = mask.word;
    aggregate.mask |= mask.mask;
    aggregate.backward |= mask.backward;
    sites += weight;
}

void PublicationPlanner::value(ValueId id, OperationId operation, std::size_t boundary,
                               const LogicalType& type) {
    const auto& activity = shape_.activity;
    const auto& row = activity.values[boundary];
    // Event-two-layer ports are observed only in Output. A recomputed
    // Output definition has a separate slot from its Compute producer.
    const bool output = activity.hasOutputDirty(id) && !activity.outputDefinitions.contains(id);
    std::vector<Activity::WordMask> effWords;
    if (activity.hotPlan) {
        effWords.reserve(row.words.size());
        for (const auto& w : row.words) {
            const auto eff = activity.effectiveWordMask(w);
            if (eff.mask) effWords.push_back(eff);
        }
    }
    const auto& activeWords = activity.hotPlan ? effWords : row.words;
    if (activity.valueFilters.contains(boundary) || activity.dynamicCounts || !useScalarPublication(type, false) ||
        (activeWords.empty() && !row.eventResample && !output)) {
        if (!row.readsProducer)
            for (const auto& mask : activeWords) include(mask);
        return;
    }
    Activity::Notification key;
    key.words = activeWords;
    key.readsProducer = row.readsProducer;
    key.eventResample = row.eventResample;
    key.notifyOutput = output;
    if (const auto it = activity.eventValueBlocks.find(id); it != activity.eventValueBlocks.end())
        key.eventBlocks = it->second;
    if (const auto it = activity.outputValueBlocks.find(id); it != activity.outputValueBlocks.end())
        key.outputBlocks = it->second;
    if (const auto it = activity.outputPortBlocks.find(id); it != activity.outputPortBlocks.end())
        key.portBlocks = it->second;
    candidates_[std::move(key)].push_back({operation, id});
}

void PublicationPlanner::state(const Graph& graph, OperationId operation, std::size_t index, bool commit) {
    const auto& activity = shape_.activity;
    const auto type = grh::stateLogicalType(graph, stateDeclaration(graph, operation));
    const bool branchedCommit = commit &&
        !useBranchlessCommitWrite(graph, operation, type, activity, index, slot_, false);
    const bool eligible = !activity.stateFilters.contains(index) && !activity.dynamicCounts &&
        !activity.perfCounters && !shape_.sampling &&
        (commit ? type.shape.empty() : useBranchlessStateWrite(graph, operation, type, activity, index, slot_, false));
    Activity::Notification key;
    for (const auto& raw : activity.stateMasks(index, operation)) {
        auto mask = activity.stateMask(raw, slot_);
        if (!activity.preciseRoundContinuation) mask.backward = 0;
        if (!mask.mask) continue;
        if (eligible) key.words.push_back(mask);
        else include(mask);
    }
    if (!eligible) return;
    key.state = true;
    key.eventResample = activity.states[index].eventResample;
    if (const auto it = activity.eventStateBlocks.find(index); it != activity.eventStateBlocks.end())
        key.eventBlocks = it->second;
    if (const auto it = activity.outputStateBlocks.find(index); it != activity.outputStateBlocks.end()) {
        key.notifyOutput = true;
        key.outputBlocks = it->second;
    }
    if (!key.words.empty() || key.eventResample || !key.eventBlocks.empty() || key.notifyOutput)
        candidates_[std::move(key)].push_back({operation, {}, branchedCommit});
}

void PublicationPlanner::finish(Activity::NodePublications& plan) {
    for (const auto& [target, sites] : candidates_) {
        const auto count = sites.size();
        const auto cost = target.words.size() + target.eventResample + target.notifyOutput +
            !target.eventBlocks.empty() + !target.outputBlocks.empty() + !target.portBlocks.empty();
        const bool commits = std::ranges::all_of(sites, &Site::branchedCommit);
        const bool groupSites = [&] {
            if (count < 2) return false;
            if (commits) return cost >= 2 || count >= 5;
            if (cost >= 3) return true;
            if (cost == 2) {
                const bool hasHeavyUnit = !target.eventBlocks.empty() || !target.outputBlocks.empty() ||
                    !target.portBlocks.empty() || std::ranges::any_of(target.words, [&](const auto& word) {
                        return word.backward != 0 || !shape_.activity.byteAccumulator(word);
                    });
                return count >= 3 || hasHeavyUnit;
            }
            const bool trivialBit0Byte = target.words.size() == 1 && !target.words[0].backward &&
                shape_.activity.byteAccumulator(target.words[0]) && std::has_single_bit(target.words[0].mask) &&
                std::countr_zero(target.words[0].mask) % 8 == 0;
            return cost == 1 && (count >= 4 || (count == 3 && !trivialBit0Byte));
        }();
        if (!target.readsProducer) {
            for (const auto& mask : target.words) include(mask, groupSites ? 1 : count);
        }
        if (!groupSites) continue;
        const auto id = plan.groups.size();
        auto& group = plan.groups.emplace_back(target, std::vector<OperationId>{}, commits);
        for (const auto& site : sites) {
            group.operations.push_back(site.operation);
            if (target.state) writes_.emplace(site.operation, id);
            else values_.emplace(site.value, id);
        }
    }
    for (const auto& [_, entry] : words_)
        if (entry.second >= 2) plan.words.push_back(entry.first);
}

std::string PublicationPlanner::change(ValueId value, std::string_view frame) const {
    const auto it = values_.find(value);
    return it == values_.end() ? "" : std::string(frame) + Activity::changeName(slot_, it->second);
}

std::string PublicationPlanner::change(OperationId op, std::string_view frame) const {
    const auto it = writes_.find(op);
    return it == writes_.end() ? "" : std::string(frame) + Activity::changeName(slot_, it->second);
}

RowRead planRowRead(const LogicalType& type) {
    if (type.shape.empty()) return RowRead::Element;
    return type.width / type.leafWidth() > inlineReadLanes ? RowRead::Borrow : RowRead::Inline;
}

Concat planConcat(const Graph& graph, std::span<const ValueId> args,
                  const LogicalType& type, const ElementWidths* elements) {
    if (!type.shape.empty() || largeWidth(type.width)) return Concat::Flat;
    if (type.width > 4096 && std::ranges::all_of(args, [&](ValueId arg) {
            return storageType(graph, arg, elements).shape.empty();
        }))
        return Concat::PairTree;
    constexpr int32_t wordWidth = 64;
    // Clang 22.1.2 miscompiles the 56-way one-bit StoreQueue match-mask concat;
    // isolate short groups so the SLP pass cannot mix comparison-result lanes.
    if (type.width > 32 && type.width <= wordWidth && args.size() == static_cast<std::size_t>(type.width) &&
        std::ranges::all_of(args, [&](ValueId arg) {
            return graph.valueWidth(arg) == 1 && storageType(graph, arg, elements).shape.empty();
        }))
        return Concat::BitGroups;
    if (type.width > wordWidth && args.size() >= wordWidth && std::ranges::all_of(args, [&](ValueId arg) {
            const auto source = storageType(graph, arg, elements);
            return source.shape.empty() && source.width <= wordWidth;
        }))
        return Concat::WordGroups;
    return Concat::Flat;
}

bool useRepeatFill(const Graph& graph, std::span<const ValueId> args,
                   const LogicalType& type, const ElementWidths* elements) {
    if (type.shape.empty() || args.empty() ||
        !std::ranges::all_of(args, [&](ValueId arg) { return arg == args.front(); }))
        return false;
    const auto source = storageType(graph, args.front(), elements);
    return source.shape.empty() && source.width == type.leafWidth() &&
           type.width / source.width == static_cast<int64_t>(args.size());
}

std::size_t repeatedLeaves(const Graph& graph, std::span<const ValueId> args, std::size_t i,
                           bool reverse, int32_t offset, const LogicalType& type, const ElementWidths* elements) {
    constexpr std::size_t minimum = 8;
    if (args.size() - i < minimum || type.shape.empty()) return 1;
    const auto at = [&](std::size_t j) { return args[reverse ? args.size() - j - 1 : j]; };
    const auto first = at(i);
    if (at(i + 1) != first) return 1;
    const auto source = storageType(graph, first, elements);
    if (!source.shape.empty() || source.width != type.leafWidth() || offset % source.width) return 1;
    std::size_t end = i + 2;
    while (end < args.size() && at(end) == first) ++end;
    return end - i < minimum ? 1 : end - i;
}

ConcatLeaf planConcatLeaf(const LogicalType& type, const LogicalType& source, int32_t offset) {
    if (type.shape.empty()) {
        if (source.shape.empty()) return ConcatLeaf::Shift;
        if (!largeWidth(type.width) && source.width / source.leafWidth() <= inlineReadLanes &&
            !largeWidth(source.leafWidth()))
            return ConcatLeaf::NativePack;
    } else if (offset % type.leafWidth() == 0 && source.leafWidth() == type.leafWidth()) {
        return source.shape.empty() ? ConcatLeaf::StoreLeaf : ConcatLeaf::CopyLeaves;
    } else if (type.kind == ValueType::Logic && source.kind == ValueType::Logic &&
               !largeWidth(type.leafWidth()) && !largeWidth(source.leafWidth())) {
        const auto leaf = type.leafWidth();
        const auto cells = (int64_t{source.width} + offset % leaf + leaf - 1) / leaf;
        const auto limit = leaf == 1 && source.shape.empty() ? 64 : 32;
        if (cells <= limit && source.width / source.leafWidth() <= 32) return ConcatLeaf::NativeInsert;
    }
    return ConcatLeaf::CopyBits;
}

bool useTaskArgumentTable(std::size_t args, bool hasFormat) {
    constexpr std::size_t tableThreshold = 128;
    return args + hasFormat >= tableThreshold;
}

ArrayConstant planArrayConstant(const slang::SVInt& bits, const LogicalType& type) {
    if (bits == slang::SVInt(type.width, 0, type.isSigned)) return ArrayConstant::Zero;
    const auto leaf = type.leafWidth();
    const auto count = type.width / leaf;
    const auto first = bits.slice(leaf - 1, 0);
    for (auto i = 1; i < count; ++i)
        if (bits.slice((i + 1) * leaf - 1, i * leaf) != first)
            return ArrayConstant::List;
    return ArrayConstant::Fill;
}

bool useScalarPublication(const LogicalType& type, bool observed) {
    return !observed && type.shape.empty() && type.kind == ValueType::Logic && type.width <= 64;
}

bool useBitRangeWrite(const LogicalType& leaf, bool array) {
    return (array || leaf.kind == ValueType::Logic) && leaf.width > 64;
}

std::size_t dataOperand(const Graph& graph, OperationId op) {
    const auto kind = graph.opKind(op);
    const bool masked = kind == sim::op::latchWritePort || kind == sim::op::registerWriteMaskPort ||
                        kind == sim::op::registerWriteArrayMaskPort;
    return graph.opOperands(op).size() - (masked ? 2 : 1);
}

ValueId writeEnable(const Graph& graph, OperationId op) {
    const auto slot = graph.opKind(op) == sim::op::latchWritePort ? 0 : 1;
    return graph.opOperands(op)[slot];
}

bool needsWriteMask(const Graph& graph, OperationId write, const LogicalType& type, bool inPlace) {
    const auto kind = graph.opKind(write);
    if (kind != sim::op::latchWritePort && kind != sim::op::registerWriteMaskPort &&
        kind != sim::op::registerWriteArrayMaskPort) return false;
    if (!inPlace) return true;
    // Prove full coverage of the selected row, including every packed leaf.
    const auto args = graph.opOperands(write);
    auto width = type.width;
    if (kind == sim::op::registerWriteArrayMaskPort)
        for (std::size_t i = 0; i < args.size() - 4; ++i) width /= type.shape[i];
    const auto bits = simplify::logicConstant(graph, args.back());
    return !bits || width > bits->getBitWidth() || !bool(bits->resize(width).reductionAnd());
}

std::size_t branchlessRowBytes(const Graph& graph, OperationId write, const LogicalType& type,
                              const LogicalType& data, const ActivityPlan& activity,
                              std::size_t state, std::size_t slot,
                              std::span<const ActivityPlan::WordMask> merged) {
    if (!activity.byteDispatch() || !activity.eventTwoLayer || !activity.preciseRoundContinuation ||
        activity.dynamicCounts || activity.perfCounters || slot == noNode || type.shape.empty() ||
        type.kind != ValueType::Logic || type.domain != LogicDomain::TwoState ||
        data.kind != ValueType::Logic || data.domain != LogicDomain::TwoState || data.shape.empty())
        return 0;
    const auto leaf = type.leafWidth();
    if (leaf > 64 || leaf != data.leafWidth()) return 0;
    const auto kind = graph.opKind(write);
    const bool indexed = kind == sim::op::registerWriteArrayPort || kind == sim::op::registerWriteArrayMaskPort;
    auto width = type.width;
    if (indexed)
        for (std::size_t i = 0; i < dataOperand(graph, write) - 2; ++i) width /= type.shape[i];
    if (width <= leaf || data.width != width) return 0;
    const std::size_t bytes = (width / leaf) * (leaf <= 8 ? 1 : leaf <= 16 ? 2 : leaf <= 32 ? 4 : 8);
    if (bytes > 64) return 0;
    // Only OR into an existing aggregate. Table rows have a per-node flag.
    const auto& row = activity.states[state];
    if (row.tableBegin != noNode && !activity.leafReaders.contains(write)) return bytes;
    if (row.eventResample || activity.eventStateBlocks.contains(state) || activity.outputStateBlocks.contains(state))
        return 0;
    for (const auto& raw : activity.stateMasks(state, write)) {
        const auto mask = activity.stateMask(raw, slot);
        if (mask.mask && std::ranges::find(merged, mask.word, &ActivityPlan::WordMask::word) == merged.end())
            return 0;
    }
    return bytes;
}

} // namespace shape_detail

using shape_detail::dataOperand;
using shape_detail::writeEnable;

static std::pair<bool, bool> stateReaders(const ActivityPlan& activity, std::size_t state,
                                         OperationId write, std::size_t slot) {
    bool self = false, others = false;
    for (const auto& raw : activity.stateMasks(state, write)) {
        const auto word = activity.stateMask(raw, slot);
        if (!word.mask) continue;
        if (word.word == slot / activityWordBits && word.mask == (uint64_t{1} << (slot % activityWordBits)))
            self = true;
        else
            others = true;
    }
    return {self, others};
}

bool useBranchlessStateWrite(const Graph& graph, OperationId write, const LogicalType& type,
                             const ActivityPlan& activity, std::size_t state, std::size_t slot,
                             bool deferred) {
    if (activity.transfer(state) || !activity.eventTwoLayer || activity.dynamicCounts || activity.perfCounters || slot == noNode ||
        type.kind != ValueType::Logic || type.domain != LogicDomain::TwoState || type.leafWidth() > 64)
        return false;
    if (!type.shape.empty()) {
        const auto kind = graph.opKind(write);
        const bool indexed = kind == sim::op::registerWriteArrayPort || kind == sim::op::registerWriteArrayMaskPort;
        const auto axes = indexed ? dataOperand(graph, write) - 2 : 0;
        if (std::ranges::any_of(std::span(type.shape).subspan(axes), [](auto extent) { return extent != 1; }))
            return false;
    }
    if (activity.leafTableOffsets.contains(write) ||
        ((deferred || activity.states.at(state).tableBegin != noNode) && !activity.leafReaders.contains(write)))
        return false;
    const auto [self, others] = stateReaders(activity, state, write, slot);
    // A continuously enabled, self-only counter benefits from skipping unchanged stores.
    if (self && !others && type.shape.empty() && !activity.states[state].eventResample &&
        !activity.outputStateBlocks.contains(state) && simplify::constantEnable(graph, writeEnable(graph, write)))
        return false;
    return true;
}

bool useBranchlessCommitWrite(const Graph& graph, OperationId write, const LogicalType& type,
                              const ActivityPlan& activity, std::size_t state, std::size_t slot,
                              bool deferred) {
    if (!type.shape.empty() || !useBranchlessStateWrite(graph, write, type, activity, state, slot, deferred))
        return false;
    // Avoid dirtying idle, self-only wide counters.
    return type.width < 32 || activity.states[state].eventResample ||
           activity.outputStateBlocks.contains(state) || stateReaders(activity, state, write, slot).second;
}

static std::optional<uint64_t> constantCell(const Graph& graph, OperationId write, const LogicalType& type) {
    const auto args = graph.opOperands(write);
    const auto data = dataOperand(graph, write);
    uint64_t offset = 0;
    for (std::size_t axis = 0; axis + 2 < data; ++axis) {
        const auto coordinate = transform::detail::boundedConstantIndex(graph, args[axis + 2]);
        const auto extent = static_cast<uint64_t>(type.shape[axis]);
        if (!coordinate || *coordinate >= extent) return std::nullopt;
        offset = offset * extent + *coordinate;
    }
    return offset;
}

bool useBranchlessWriteGuard(const Graph& graph, OperationId write, const LogicalType& type,
                             const ActivityPlan& activity, std::size_t state, std::size_t slot,
                             bool deferred) {
    if (type.shape.empty()) {
        if (!useBranchlessCommitWrite(graph, write, type, activity, state, slot, deferred)) return false;
    } else if (!useBranchlessStateWrite(graph, write, type, activity, state, slot, deferred)) return false;
    const auto args = graph.opOperands(write);
    if (dataOperand(graph, write) + 1 < args.size() && !graph.valueLogicalType(args.back()).shape.empty())
        return false;
    return type.shape.empty() || smallLeafArray(type) || constantCell(graph, write, type).has_value();
}

LogicalType storageType(const Graph& graph, ValueId value, const ElementWidths* elements) {
    auto type = graph.valueLogicalType(value);
    if (elements) {
        if (const auto found = elements->find(value); found != elements->end()) {
            type.shape = {type.width / found->second};
        }
    }
    return type;
}

bool coalescesPublication(const PublicationRows* rows, std::size_t row) {
    if (!rows) return false;
    const auto entry = rows->find(row);
    return entry != rows->end() && entry->second;
}

bool isEdgeDrivenCall(const Graph& graph, OperationId operation) {
    return isCall(graph.opKind(operation)) &&
        readAttribute<bool>(graph, operation, "eventDriven").value_or(false) &&
        readAttribute<std::string>(graph, operation, "procKind") != "initial";
}

bool inlineProjection(const LogicalType& source, const LogicalType& dest,
                      int64_t from, int64_t count) {
    const auto narrowPair = [](const LogicalType& scalar, const LogicalType& array) {
        return scalar.shape.empty() && scalar.width <= 64 && !array.shape.empty() && array.leafWidth() <= 8;
    };
    const auto limit = narrowPair(source, dest) || narrowPair(dest, source) ? 64 : inlineReadLanes;
    return source.kind == ValueType::Logic && dest.kind == ValueType::Logic &&
           !largeWidth(source.leafWidth()) && !largeWidth(dest.leafWidth()) &&
           dest.width / dest.leafWidth() <= limit &&
           (from % source.leafWidth() + count + source.leafWidth() - 1) /
               source.leafWidth() <= limit;
}

// Propagate sink ownership backwards. A shared definition and all its
// ancestors belong to the prefix. No edge can connect two private sequences.
EventLayout eventLayout(const Graph& graph, const Schedule& schedule) {
    const auto& ops = schedule.cones.event;
    const auto threads = schedule.simThreads;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> indexOf;
    indexOf.reserve(ops.size());
    for (std::size_t i = 0; i < ops.size(); ++i) indexOf.emplace(ops[i], i);

    std::vector<std::vector<std::size_t>> users(ops.size());
    for (std::size_t i = 0; i < ops.size(); ++i) {
        for (auto input : graph.opOperands(ops[i])) {
            const auto def = graph.valueDef(input);
            if (!def) continue;
            if (const auto it = indexOf.find(def); it != indexOf.end())
                users[it->second].push_back(i);
        }
    }

    for (auto& list : users) {
        std::ranges::sort(list);
        list.erase(std::unique(list.begin(), list.end()), list.end());
    }

    // Keep sibling detectors sharing a bounded Event cone on the same private
    // lane instead of splitting them round-robin into the serial prefix.
    std::vector<std::size_t> parent(ops.size()), compSize(ops.size(), 1);
    std::iota(parent.begin(), parent.end(), std::size_t{0});
    const auto find = [&](std::size_t x) {
        while (parent[x] != x) x = parent[x] = parent[parent[x]];
        return x;
    };
    const auto cap = std::max<std::size_t>(1, (ops.size() + 2 * threads - 1) / (2 * threads));
    std::vector<std::size_t> defs(ops.size());
    std::iota(defs.begin(), defs.end(), std::size_t{0});
    std::ranges::stable_sort(defs, {}, [&](std::size_t i) { return users[i].size(); });
    for (auto d : defs) {
        if (users[d].empty() || users[d].size() > 32) continue;
        const auto rd = find(d);
        std::size_t combined = compSize[rd];
        std::vector<std::size_t> roots{rd};
        for (auto u : users[d]) {
            const auto ru = find(u);
            if (std::ranges::find(roots, ru) == roots.end()) {
                roots.push_back(ru);
                combined += compSize[ru];
            }
        }
        if (combined > cap) continue;
        for (std::size_t k = 1; k < roots.size(); ++k) {
            parent[roots[k]] = rd;
            compSize[rd] += compSize[roots[k]];
        }
    }

    std::vector<std::size_t> roots;
    roots.reserve(ops.size());
    for (std::size_t i = 0; i < ops.size(); ++i)
        if (parent[i] == i) roots.push_back(i);
    std::ranges::stable_sort(roots, [&](std::size_t a, std::size_t b) {
        return compSize[a] != compSize[b] ? compSize[a] > compSize[b] : a > b;
    });
    std::vector<std::size_t> load(threads), compOwner(ops.size());
    if (ops.size() >= 64 * threads) load[0] = ops.size() / (2 * threads);
    for (auto r : roots) {
        const auto t = static_cast<std::size_t>(std::ranges::min_element(load) - load.begin());
        compOwner[r] = t + 1;
        load[t] += compSize[r];
    }

    std::unordered_map<OperationId, std::size_t, OperationIdHash> lane;
    lane.reserve(ops.size() * 2);
    for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
        const auto op = *it;
        auto& owner = lane.try_emplace(op, 0).first->second;
        if (owner == 0)
            owner = compOwner[find(indexOf.at(op))];
        for (auto input : graph.opOperands(op)) {
            const auto def = graph.valueDef(input);
            if (!def) continue;
            auto [pos, fresh] = lane.emplace(def, owner);
            if (!fresh && pos->second != owner) pos->second = threads + 1;
        }
    }
    EventLayout result;
    std::vector<std::vector<OperationId>> groups(threads + 1);
    // Keep clock and input paths together so their resampling need not
    // revisit unrelated state reads. Both subsequences remain topological.
    std::unordered_set<OperationId, OperationIdHash> late;
    ValueSet hot;
    for (const auto& port : graph.inputPorts()) hot.insert(port.value);
    for (auto op : ops) {
        const auto owner = lane.at(op);
        groups[owner > threads ? 0 : owner].push_back(op);
        if (graph.opKind(op) == sim::op::edgeDetect ||
            std::ranges::any_of(graph.opOperands(op), [&](auto value) { return hot.contains(value); })) {
            late.insert(op);
            for (auto value : graph.opResults(op)) hot.insert(value);
        }
    }
    for (auto& group : groups) {
        std::stable_partition(group.begin(), group.end(), [&](auto op) { return !late.contains(op); });
        result.order.insert(result.order.end(), group.begin(), group.end());
        result.ends.push_back(result.order.size());
    }
    return result;
}

namespace {

enum class ShapeStep { PlanStorageAndScopes };

constexpr AgendaStep<ShapeStep> shapeAgenda[] = {
    {ShapeStep::PlanStorageAndScopes, {}, CandidateSelection::All, AgendaStop::AfterScan},
};

using OperationPositions = std::unordered_map<OperationId, std::size_t, OperationIdHash>;

struct NodeDecoders {
    OperationPositions familyByOperation; // Index in the box's decoder family list.
    std::vector<Statement> statements;
};

class ElementPlanner {
public:
    explicit ElementPlanner(const Graph& graph)
        : graph_(graph), ports_(simplify::externalPortValues(graph)) {}

    ElementWidths run() {
        for (const auto op : graph_.operations()) {
            const auto kind = graph_.opKind(op);
            if (kind != grh::op::concat && kind != grh::op::assign) continue;
            const auto result = graph_.opResults(op).front();
            if (graph_.valueWidth(result) > 64)
                width(result);
        }
        std::erase_if(widths_, [](const auto& entry) { return entry.second == 0; });
        return std::move(widths_);
    }

private:
    // A packed result may take on an element representation only when all of
    // its consumers can preserve it. Encapsulated fixed-point graphs are
    // opaque. Their operations do not occur in this analysis.
    int32_t width(ValueId value) {
        if (const auto found = widths_.find(value); found != widths_.end()) return found->second;
        const auto type = graph_.valueLogicalType(value);
        if (type.kind != ValueType::Logic) return 0;
        if (!type.shape.empty()) return type.leafWidth();
        if (type.width <= 64) return 0;
        const auto def = graph_.valueDef(value);
        if (!def || graph_.valueIsOutput(value) || graph_.valueIsInout(value) ||
            ports_.contains(value))
            return 0;
        const auto kind = graph_.opKind(def);
        if (kind != grh::op::concat && kind != grh::op::assign) return 0;
        if (kind == grh::op::assign) {
            const auto source = graph_.valueLogicalType(graph_.opOperands(def).front());
            if (source.kind != ValueType::Logic || source.width != type.width) return 0;
        }

        const auto users = graph_.valueUsers(value);
        if (users.empty()) return 0;
        int32_t leaf = 0;
        for (const auto& user : users) {
            const auto consumer = graph_.opKind(user.operation);
            if (consumer != grh::op::assign && consumer != grh::op::concat) {
                leaf = 0;
                break;
            }
            const auto result = graph_.opResults(user.operation).front();
            if (consumer == grh::op::assign && graph_.valueWidth(result) != type.width) {
                leaf = 0;
                break;
            }
            const auto next = width(result);
            if (!next || (leaf && leaf != next) || type.width % next != 0) {
                leaf = 0;
                break;
            }
            leaf = next;
        }
        widths_.emplace(value, leaf);
        return leaf;
    }

    const Graph& graph_;
    ValueSet ports_;
    ElementWidths widths_;
};

class Storage {
public:
    explicit Storage(std::string prefix) : prefix_(std::move(prefix)) {}

    void selectOwner(std::size_t owner) {
        if (owner == owner_) return;
        owner_ = owner;
        byType_.clear();
    }

    void alignRun(std::size_t runOwner, const std::string& type, std::size_t elemBytes) {
        if (elemBytes == 0 || elemBytes >= 64) return;
        const auto [entry, inserted] = byType_.try_emplace(type, pools_.size());
        if (inserted) pools_.push_back({type, 0, false, true, runOwner});
        auto& pool = pools_[entry->second];
        pool.align64 = true;
        if (pool.lastRunOwner != runOwner) {
            const std::size_t cellsPerLine = 64 / elemBytes;
            if (cellsPerLine > 1 && pool.cells % cellsPerLine != 0)
                pool.cells = ((pool.cells + cellsPerLine - 1) / cellsPerLine) * cellsPerLine;
            pool.lastRunOwner = runOwner;
        }
    }

    std::pair<std::size_t, std::size_t> allocate(const std::string& type, bool fillElements = false,
                                                 bool forceAlign64 = false) {
        const auto [entry, inserted] = byType_.try_emplace(type, pools_.size());
        if (inserted) pools_.push_back({type, 0, fillElements, forceAlign64, noNode});
        else if (forceAlign64) pools_[entry->second].align64 = true;
        return {entry->second, pools_[entry->second].cells++};
    }

    std::size_t poolCount() const noexcept { return pools_.size(); }

    std::string add(const std::string& type) {
        const auto [pool, cell] = allocate(type);
        return storageCellName(prefix_, pool, cell);
    }

    void declare(Shape& shape) const {
        for (std::size_t i = 0; i < pools_.size(); ++i) {
            const auto& pool = pools_[i];
            declareStoragePool(shape, prefix_, i, pool.type, pool.cells, pool.fillElements, pool.align64);
        }
    }

private:
    std::string prefix_;
    std::size_t owner_ = noNode;
    struct Pool {
        std::string type;
        std::size_t cells;
        bool fillElements;
        bool align64 = false;
        std::size_t lastRunOwner = noNode;
    };
    std::unordered_map<std::string, std::size_t> byType_;
    std::vector<Pool> pools_;
};

void planPublication(PublicationRows& rows, std::size_t row) {
    const auto [entry, inserted] = rows.try_emplace(row, false);
    if (!inserted) entry->second = true;
}

struct StorageCell {
    std::string pool;
    std::size_t index;
};

std::optional<StorageCell> storageCell(std::string_view name) {
    if (!name.starts_with("grh_storage_") || !name.ends_with(']')) return std::nullopt;
    const auto bracket = name.find('[');
    if (bracket == std::string_view::npos) return std::nullopt;
    std::size_t index = 0;
    const auto parsed = std::from_chars(name.data() + bracket + 1, name.data() + name.size() - 1, index);
    if (parsed.ec != std::errc{} || parsed.ptr != name.data() + name.size() - 1) return std::nullopt;
    return StorageCell{std::string(name.substr(0, bracket)), index};
}

void planDecoderLookup(const DecodeFamily& family, DecodeShape& result) {
    const auto& rows = family.rows;
    result.first = rows.front().constant;
    result.span = rows.back().constant - result.first;
    if (shape_detail::useDecoderSlots(result.span, rows.size())) {
        if (result.span + 1 == rows.size()) return;
        result.lookup = DecodeShape::Lookup::SlotTable;
        result.slots.reserve(result.span + 1);
        std::size_t row = 0;
        for (std::uint64_t offset = 0; offset <= result.span; ++offset) {
            const auto match = row < rows.size() && rows[row].constant - result.first == offset;
            result.slots.push_back(match ? ++row : 0);
        }
        return;
    }

    result.multiplier = shape_detail::hashDecoderRows(rows, result.slots);
    if (result.multiplier) {
        result.lookup = DecodeShape::Lookup::HashedSlots;
        return;
    }

    result.lookup = DecodeShape::Lookup::SparseTree;
    auto& branches = result.branches;
    const auto leafBase = rows.size() - 1;
    branches.reserve(leafBase);
    const auto build = [&](const auto& self, std::size_t begin, std::size_t end) -> std::size_t {
        if (end - begin == 1) return leafBase + begin;
        const auto bit = std::bit_floor(rows[begin].constant ^ rows[end - 1].constant);
        const auto middle = std::partition_point(rows.begin() + begin, rows.begin() + end,
            [bit](const DecodeRow& row) { return (row.constant & bit) == 0; }) - rows.begin();
        const auto branch = branches.size();
        branches.push_back({bit, 0, 0});
        const auto zero = self(self, begin, middle);
        const auto one = self(self, middle, end);
        branches[branch] = {bit, zero, one};
        return branch;
    };
    build(build, 0, rows.size());
}

DecodeShape planDecoder(const DecodeFamily& family, partition::NodeId node,
                        std::string input, const ValueNames& names, const Boundaries& boundaries,
                        const ActivityPlan& activity) {
    DecodeShape result;
    result.node = node;
    result.input = std::move(input);
    result.rows.reserve(family.rows.size());
    for (const auto& item : family.rows) {
        const auto cell = storageCell(names.at(item.result));
        if (!cell)
            throw std::logic_error("Decoder result has no persistent storage slot");
        if (result.rows.empty()) {
            result.resultPool = cell->pool;
            result.resultBase = cell->index;
        }
        if (cell->pool != result.resultPool || cell->index != result.resultBase + result.rows.size())
            throw std::logic_error("Decoder result storage is not contiguous");
        bool eventResample = false;
        if (const auto boundary = boundaries.find(item.result); boundary != boundaries.end()) {
            for (const auto& rawMask : activity.valueMasks(boundary->second)) {
                const auto mask = activity.effectiveWordMask(rawMask);
                if (mask.mask) result.words.push_back(mask);
            }
            eventResample = activity.values[boundary->second].eventResample;
        }
        result.rows.push_back({cell->index, result.words.size(), eventResample});
    }
    planDecoderLookup(family, result);
    return result;
}

void addConeFields(Storage& storage, const Graph& graph, std::span<const OperationId> operations,
                   const ValueSet& externallyRead, const Boundaries& boundaries,
                   std::size_t blockSize, ValueNames& names, const ElementWidths& elements,
                   const ValueNames& stringLiterals, std::span<const std::size_t> blockIds = {})
{
    const auto blockOf = [&](std::size_t i) { return blockIds.empty() ? i / blockSize : blockIds[i]; };
    OperationPositions positions;
    positions.reserve(operations.size());
    for (std::size_t i = 0; i < operations.size(); ++i)
        positions.emplace(operations[i], blockOf(i));
    for (std::size_t i = 0; i < operations.size(); ++i) {
        const auto block = blockOf(i);
        for (const auto value : graph.opResults(operations[i])) {
            if (stringLiterals.contains(value)) continue;
            bool persist = externallyRead.contains(value) || boundaries.contains(value);
            if (!persist) {
                for (const auto& user : graph.valueUsers(value)) {
                    const auto found = positions.find(user.operation);
                    if (found != positions.end() && found->second != block) {
                        persist = true;
                        break;
                    }
                }
            }
            if (persist && !names.contains(value))
                names.emplace(value, storage.add(privateType(storageType(graph, value, &elements))));
        }
    }
}

ValueNames localValues(const Graph& graph, std::span<const OperationId> operations,
                       const ValueNames& persistent, std::string_view prefix,
                       std::vector<Statement>& statements, const ElementWidths& elements,
                       const ValueNames& stringLiterals,
                       const ValueSet& deferred = {}, const partition::LocalNode* local = nullptr,
                       std::size_t* removedDeclarations = nullptr)
{
    ValueNames names;
    for (std::size_t i = 0; i < operations.size(); ++i) {
        const auto operation = operations[i];
        for (const auto value : graph.opResults(operation)) {
            if (persistent.contains(value) || stringLiterals.contains(value)) continue;
            if (local && local->members[i].omit) {
                *removedDeclarations += !deferred.contains(value);
                continue;
            }
            auto name = std::string(prefix) + number(value.index);
            if (!deferred.contains(value))
                statements.push_back({{}, declareLocal(privateType(storageType(graph, value, &elements)), name)});
            names.emplace(value, std::move(name));
        }
    }
    return names;
}

bool externallyObservesOutputs(const Graph& graph, OperationId op) {
    const auto kind = graph.opKind(op);
    if (kind == sim::op::dpicCall) return true;
    if (kind != sim::op::systemTask) return false;
    const auto name = readAttribute<std::string>(graph, op, "name").value_or("");
    auto task = std::string_view(name);
    if (task.starts_with('$')) task.remove_prefix(1);
    return task == "finish" || task == "stop" || task == "fatal";
}

constexpr std::size_t segmentSourceBudget = 512 * 1024;
// Long runs of independent scalar slices can dominate LLVM constraint
// elimination well before the source budget is exhausted.
constexpr std::size_t segmentLimbStatements = 512;
// Dense selects are costly for LLVM's store analysis.
constexpr std::size_t segmentCellSelects = 512;

std::size_t selectCount(const Statement& statement) {
    constexpr std::string_view select = " ? grh_val : ";
    std::size_t count = 0;
    const auto& code = statement.code;
    for (auto pos = code.find(select); pos != code.npos; pos = code.find(select, pos + select.size()))
        ++count;
    return count;
}

bool usesLimbLoad(const Statement& statement) {
    return statement.code.find("grh_runtime::loadBitIntLimb(") != std::string::npos;
}

bool placeholder(const Statement& statement) {
    return statement.code.find_first_not_of(" \t\r\n") == std::string::npos;
}

std::vector<std::size_t> computeLocalBufferLocks(std::span<const Statement> statements) {
    // Keep stack-local grhsim-progsynth buffers (grh_ps_{mat,wbnz,popm}_<digits>)
    // strictly inside a single segment so segment splitting never separates their
    // declaration from downstream references.
    constexpr std::string_view prefixes[] = {"grh_ps_mat_", "grh_ps_wbnz_", "grh_ps_popm_"};
    auto isDigit = [](char c) noexcept { return c >= '0' && c <= '9'; };
    auto isIdent = [](char c) noexcept {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    };
    std::unordered_map<std::string_view, std::pair<std::size_t, std::size_t>> ranges;
    for (std::size_t i = 0; i < statements.size(); ++i) {
        const std::string_view code = statements[i].code;
        if (code.find("grh_ps_") == std::string_view::npos) continue;
        for (const std::string_view pfx : prefixes) {
            for (std::size_t pos = code.find(pfx); pos != std::string_view::npos;
                 pos = code.find(pfx, pos + pfx.size())) {
                if (pos > 0 && isIdent(code[pos - 1])) continue;
                std::size_t end = pos + pfx.size();
                while (end < code.size() && isDigit(code[end])) ++end;
                if (end == pos + pfx.size()) continue;
                if (end < code.size() && isIdent(code[end])) continue;
                const std::string_view token = code.substr(pos, end - pos);
                auto [it, inserted] = ranges.emplace(token, std::pair{i, i});
                if (!inserted) it->second.second = i;
            }
        }
    }
    if (ranges.empty()) return {};
    std::vector<std::size_t> lockEnd(statements.size(), 0);
    for (const auto& [token, span] : ranges) {
        if (span.second > span.first) {
            auto& entry = lockEnd[span.first];
            entry = std::max(entry, span.second + 1);
        }
    }
    return lockEnd;
}

std::vector<std::size_t> enforceLocalBufferLocks(std::span<const Statement> statements,
                                                 std::span<const std::size_t> ends) {
    const auto lockEnd = computeLocalBufferLocks(statements);
    if (lockEnd.empty() || ends.size() <= 1) return {ends.begin(), ends.end()};
    std::vector<std::size_t> merged;
    merged.reserve(ends.size());
    std::size_t begin = 0;
    std::size_t activeLockEnd = 0;
    for (const auto end : ends) {
        for (; begin < end && begin < lockEnd.size(); ++begin) {
            if (lockEnd[begin] > activeLockEnd) activeLockEnd = lockEnd[begin];
        }
        if (end < activeLockEnd && end < ends.back()) continue;
        merged.push_back(end);
    }
    return merged;
}

std::vector<std::size_t> limitSegmentSource(std::span<const Statement> statements,
                                            std::span<const std::size_t> ends, std::size_t maxOps)
{
    const auto lockEnd = computeLocalBufferLocks(statements);
    std::vector<std::size_t> limited;
    std::size_t begin = 0;
    std::size_t activeLockEnd = 0;
    std::size_t bytes = 0, emittedOps = 0, limbStatements = 0, cellSelects = 0;
    for (const auto end : ends) {
        for (; begin < end; ++begin) {
            if (placeholder(statements[begin])) continue;
            const auto next = statements[begin].code.size();
            const bool limb = usesLimbLoad(statements[begin]);
            const auto selects = selectCount(statements[begin]);
            const bool locked = begin < activeLockEnd;
            if (!locked && emittedOps &&
                (emittedOps >= maxOps || (bytes && bytes + next > segmentSourceBudget) ||
                 (cellSelects + selects > segmentCellSelects) ||
                 (limb && limbStatements >= segmentLimbStatements))) {
                limited.push_back(begin);
                bytes = 0;
                emittedOps = 0;
                limbStatements = 0;
                cellSelects = 0;
            }
            if (!lockEnd.empty() && begin < lockEnd.size() && lockEnd[begin] > activeLockEnd) {
                activeLockEnd = lockEnd[begin];
            }
            bytes += next;
            limbStatements += limb;
            cellSelects += selects;
            ++emittedOps;
        }
        const bool lockedAtEnd = end < activeLockEnd && end < ends.back();
        if (!lockedAtEnd) {
            if (emittedOps) limited.push_back(end);
            else if (!limited.empty()) limited.back() = end;
            bytes = 0;
            emittedOps = 0;
            limbStatements = 0;
            cellSelects = 0;
        }
    }
    return limited;
}

// Mark references as they are lowered so segmentation can find the exact
// live values, including the operands introduced by local rewrites.
class SegmentLocals {
public:
    std::string add(std::string type, std::string name, bool zeroInit = false) {
        const auto slot = values_.size();
        values_.push_back({std::move(type), std::move(name)});
        values_.back().zeroInit = zeroInit;
        return "\x1f" + number(slot) + "\x1f";
    }

    void recordWriteGuard(std::size_t begin, std::size_t end, const std::string& enable) {
        if (begin == end) return;
        if (!guards_.empty() && guards_.back().end == begin && guards_.back().enable == enable)
            guards_.back().end = end;
        else
            guards_.push_back({begin, end, enable});
    }

    void finish(std::vector<Statement>& statements, std::vector<std::size_t> ends,
                Shape::NodeSegments& segments, std::span<DecodeShape> decoders,
                std::span<const std::size_t> families, bool poolFrame) {
        std::size_t begin = 0;
        for (std::size_t segment = 0; segment < ends.size(); ++segment) {
            for (; begin < ends[segment]; ++begin) {
                shape_detail::visitSegmentReferences(statements[begin].code, values_, [&](auto, auto, auto& value) {
                    if (value.first == partition::noNode) value.first = segment;
                    value.last = segment;
                });
            }
        }
        // Only complete leaf segments inside a single sampled-enable scope can move.
        // Discover lifetimes first so removing a leaf's guard keeps its caller's frame slot.
        auto guard = guards_.begin();
        begin = 0;
        for (std::size_t segment = 0; segment < ends.size() && guard != guards_.end(); ++segment) {
            const auto end = ends[segment];
            auto last = end;
            while (begin < last && placeholder(statements[begin])) ++begin;
            while (begin < last && placeholder(statements[last - 1])) --last;
            while (guard != guards_.end() && guard->end <= begin) ++guard;
            for (auto range = guard; range != guards_.end() && range->begin < last; ++range) {
                const auto first = std::max(begin, range->begin);
                const auto stop = std::min(last, range->end);
                const bool hoist = first == begin && stop == last;
                if (hoist) {
                    if (segments.callGuards.empty()) segments.callGuards.resize(ends.size());
                    segments.callGuards[segment] = range->enable;
                } else if (stop - first < 2) {
                    continue;
                }
                const auto prefix = openGuard(range->enable);
                for (auto i = first; i < stop; ++i) {
                    auto& code = statements[i].code;
                    if (!code.starts_with(prefix)) throw std::logic_error("Inconsistent sampled write guard");
                    // Retain each inner scope and line count. Segment declarations
                    // are prepended outside the combined guard below.
                    code.erase(0, prefix.size() - 2);
                }
                if (!hoist) {
                    statements[first].code.insert(0, prefix.substr(0, prefix.size() - 1));
                    auto& tail = statements[stop - 1].code;
                    tail.insert(tail.size() - 1, "}");
                }
            }
            begin = end;
        }
        renderSegmentStorage(statements, ends, values_, segments, poolFrame);
        for (auto& condition : segments.callGuards) renderSegmentReferences(condition, values_);
        for (const auto family : families) renderSegmentReferences(decoders[family].input, values_);
        if (ends.size() > 1 || !segments.fields.empty()) segments.ends = std::move(ends);
    }

private:
    struct GuardRange {
        std::size_t begin, end;
        std::string enable;
    };
    std::vector<GuardRange> guards_;
    std::vector<shape_detail::SegmentValue> values_;
};

ValueNames segmentValues(const Graph& graph, std::span<const OperationId> operations,
                         const ValueNames& persistent, const ElementWidths& elements,
                         const partition::GuardedWrites& guards, const partition::LocalNode* local,
                         SegmentLocals& slots, const ValueNames& stringLiterals)
{
    ValueSet privateWrites;
    for (const auto& [write, producers] : guards.producers)
        for (const auto member : producers)
            privateWrites.insert(graph.opResults(operations[member]).front());
    ValueNames names;
    for (std::size_t i = 0; i < operations.size(); ++i) {
        if (local && local->members[i].omit) continue;
        for (const auto value : graph.opResults(operations[i])) {
            if (persistent.contains(value) || stringLiterals.contains(value)) continue;
            auto name = "grh_l_" + number(value.index);
            if (!privateWrites.contains(value))
                name = slots.add(privateType(storageType(graph, value, &elements)), std::move(name),
                                 guards.sharedValues.contains(value));
            names.emplace(value, std::move(name));
        }
    }
    return names;
}

std::optional<int64_t> writeGroupId(const Graph& graph, OperationId op) {
    if (!partition::isWrite(graph.opKind(op))) return std::nullopt;
    return readAttribute<int64_t>(graph, op, simplify::writeGroupAttr);
}

struct WriteTail {
    std::size_t begin = partition::noNode;
    std::vector<ValueId> enables;
};

bool immediateTask(const Graph& graph, OperationId task) {
    if (graph.opKind(task) != sim::op::systemTask || isDelayedDisplay(graph, task) ||
        !graph.opResults(task).empty()) return false;
    const auto process = readAttribute<std::string>(graph, task, "procKind");
    return process != "initial" && process != "final";
}

std::optional<std::size_t> taskReadGuard(const Graph& graph, const Node& node, const Boundaries& boundaries) {
    ValueId enable;
    bool reads = false;
    for (const auto operation : node.members) {
        const auto kind = graph.opKind(operation);
        if (!isInputSample(graph, operation) && simplify::removableLocally(graph, operation)) {
            for (const auto result : graph.opResults(operation))
                if (boundaries.contains(result)) return {};
            reads |= kind != grh::op::constant;
        } else if (immediateTask(graph, operation)) {
            const auto predicate = graph.opOperands(operation)[1];
            if (enable && enable != predicate) return {};
            enable = predicate;
        } else {
            return {};
        }
    }
    if (!reads || !enable || !boundaries.contains(enable)) return {};
    return boundaries.at(enable);
}

WriteTail planWriteTail(const Graph& graph, std::span<const OperationId> operations,
                        const shape_detail::MergedWrites& merged) {
    if (merged.empty()) return {};
    WriteTail tail;
    for (std::size_t index = 0; index < operations.size(); ++index) {
        const auto operation = operations[index];
        if (!partition::isWrite(graph.opKind(operation))) {
            if (tail.begin != partition::noNode) return {};
            continue;
        }
        if (!merged.contains(stateDeclaration(graph, operation))) return {};
        const auto enable = writeEnable(graph, operation);
        if (std::ranges::find(tail.enables, enable) != tail.enables.end()) continue;
        if (tail.enables.size() == 8 || simplify::constantEnable(graph, enable)) return {};
        if (tail.enables.empty()) tail.begin = index;
        tail.enables.push_back(enable);
    }
    return tail;
}

bool privateWriteInputs(const Graph& graph, std::span<const OperationId> operations,
                        const auto& persistent) {
    for (const auto operation : operations) {
        if (!simplify::removableLocally(graph, operation) || isInputSample(graph, operation)) return false;
        for (const auto result : graph.opResults(operation))
            if (persistent.contains(result)) return false;
    }
    return true;
}

std::string writeRangeGuard(const Graph& graph, const auto& persistent, const auto& cell,
                            const WriteTail& tail, Shape::PrivateWrites& guard) {
    if (tail.begin < 6 || tail.enables.size() < 2) return {};
    ValueId index;
    std::uint64_t first = UINT64_MAX, end = 0;
    std::size_t intervals = 0;
    std::string other;
    for (const auto enable : tail.enables) {
        if (persistent.contains(enable)) {
            if (!other.empty()) other += " | ";
            other += condition(cell(enable));
            continue;
        }
        std::optional<std::uint64_t> lower, upper;
        const auto inspect = [&](auto&& self, ValueId value, unsigned depth) -> void {
            if (!depth || persistent.contains(value)) return;
            const auto type = graph.valueLogicalType(value);
            if (!type.shape.empty() || type.kind != ValueType::Logic || type.width != 1 ||
                type.domain != LogicDomain::TwoState) return;
            const auto operation = graph.valueDef(value);
            if (!operation) return;
            const auto kind = graph.opKind(operation);
            const auto args = graph.opOperands(operation);
            if (kind == grh::op::bitAnd || kind == grh::op::logicAnd ||
                kind == grh::op::reduceOr || kind == grh::op::assign) {
                for (const auto arg : args) self(self, arg, depth - 1);
            } else if (kind == grh::op::mux) {
                if (simplify::constantZero(graph, args[1])) self(self, args[2], depth - 1);
                else if (simplify::constantZero(graph, args[2])) {
                    self(self, args[0], depth - 1);
                    self(self, args[1], depth - 1);
                }
            } else if (kind == grh::op::ge || kind == grh::op::lt) {
                if (!persistent.contains(args[0]) || (index && index != args[0])) return;
                for (const auto input : args) {
                    const auto operand = graph.valueLogicalType(input);
                    if (!operand.shape.empty() || operand.kind != ValueType::Logic || operand.isSigned ||
                        operand.width < 1 || operand.width > 64 || operand.domain != LogicDomain::TwoState) return;
                }
                const auto bits = simplify::logicConstant(graph, args[1]);
                if (!bits || bits->hasUnknown()) return;
                index = args[0];
                (kind == grh::op::ge ? lower : upper) = bits->as<std::uint64_t>();
            }
        };
        inspect(inspect, enable, 7);
        if (!lower || !upper || *lower >= *upper) return {};
        first = std::min(first, *lower);
        end = std::max(end, *upper);
        ++intervals;
    }
    if (intervals < 2) return {};
    guard.index = cell(index);
    guard.first = first;
    guard.end = end;
    guard.other = std::move(other);
    return "((static_cast<std::uint64_t>(" + guard.index + ") - " + std::to_string(first) +
           "ULL) < " + std::to_string(end - first) + "ULL)" + (guard.other.empty() ? "" : " | " + guard.other);
}

// The same controls can gate a full run of adjacent write buckets.
// These predictions affect specialization only. Check the actual bytes
// before executing any row with the common values bound as constants.
std::vector<Shape::PrivateWrites::Control> writeControls(const Graph& graph, const Boundaries& boundaries,
                                                        const Shape& shape, const WriteTail& tail) {
    if (tail.enables.size() < 2) return {};
    const auto cell = [&](ValueId value) -> const std::string& {
        return shape.boundarySlots.at(boundaries.at(value));
    };
    const auto bit = [&](ValueId value) {
        return simplify::nativeScalar(graph, value) && graph.valueWidth(value) == 1;
    };
    using Controls = std::vector<Shape::PrivateWrites::Control>;
    const auto combine = [](Controls& lhs, const Controls& rhs, bool both) {
        if (both) {
            for (const auto& term : rhs)
                if (std::ranges::find(lhs, term) == lhs.end()) lhs.push_back(term);
        } else {
            std::erase_if(lhs, [&](const auto& term) {
                return std::ranges::find(rhs, term) == rhs.end();
            });
        }
    };
    bool bucket = false;
    const auto inspect = [&](auto&& self, ValueId value, unsigned depth, bool high = true) -> Controls {
        if (!depth || !bit(value)) return {};
        if (boundaries.contains(value)) return {{cell(value), high}};
        const auto op = graph.valueDef(value);
        if (!op) return {};
        const auto kind = graph.opKind(op);
        const auto args = graph.opOperands(op);
        const auto child = [&](std::size_t i, bool positive = true) {
            return self(self, args[i], depth - 1, positive);
        };
        if (kind == grh::op::assign || kind == grh::op::reduceOr) return child(0, high);
        if (kind == grh::op::logicNot || kind == grh::op::bitNot) return child(0, !high);
        if (!high) return {};
        if (kind == grh::op::bitAnd || kind == grh::op::logicAnd ||
            kind == grh::op::bitOr || kind == grh::op::logicOr) {
            auto lhs = child(0);
            combine(lhs, child(1), kind == grh::op::bitAnd || kind == grh::op::logicAnd);
            return lhs;
        }
        if (kind == grh::op::mux) {
            const bool zeroTrue = simplify::constantZero(graph, args[1]);
            if (!zeroTrue && !simplify::constantZero(graph, args[2])) return {};
            auto result = child(zeroTrue ? 2 : 1);
            combine(result, child(0, !zeroTrue), true);
            return result;
        }
        if (kind != grh::op::ge && kind != grh::op::lt && kind != grh::op::eq) return {};
        if ((boundaries.contains(args[0]) && simplify::logicConstant(graph, args[1])) ||
            (kind == grh::op::eq && boundaries.contains(args[1]) && simplify::logicConstant(graph, args[0])))
            bucket = true;
        return {};
    };

    std::optional<Controls> cover;
    Controls bypass;
    for (const auto enable : tail.enables) {
        if (boundaries.contains(enable)) {
            if (!bit(enable)) return {};
            bypass.push_back({cell(enable), false});
            continue;
        }
        auto term = inspect(inspect, enable, 7);
        if (!cover) cover = std::move(term);
        else combine(*cover, term, false);
    }
    if (!bucket || !cover || cover->empty() || bypass.empty()) return {};
    auto& cells = *cover;
    cells.insert(cells.end(), bypass.begin(), bypass.end());
    for (std::size_t i = 0; i < cells.size(); ++i) {
        const auto& cell = cells[i].cell;
        if (!cell.starts_with("grh_storage_") || !cell.ends_with(']')) return {};
        for (std::size_t j = 0; j < i; ++j)
            if (cells[j].cell == cell) return {};
    }
    return std::move(cells);
}

} // namespace

bool shape_detail::verifyWriteControls(const Graph& graph, const Node& node, const Boundaries& boundaries,
                                       const Shape& shape, const MergedWrites& merged, NodeId id) {
    if (const auto it = shape.stickyWrites.find(id); it != shape.stickyWrites.end()) {
        if (!shape.activity.stickyEnable.contains(id) || shape.privateWrites.contains(id) ||
            !shape.nodeSegments[id].ends.empty() || shape.boundarySlots.size() != boundaries.size())
            return false;
        const auto tail = planWriteTail(graph, node.members, merged);
        if (tail.begin == noNode || !privateWriteInputs(graph, std::span(node.members).first(tail.begin), boundaries))
            return false;
        Shape::PrivateWrites expected;
        const auto cell = [&](ValueId v) -> const auto& { return shape.boundarySlots[boundaries.at(v)]; };
        expected.controls = writeControls(graph, boundaries, shape, tail);
        if (writeRangeGuard(graph, boundaries, cell, tail, expected).empty() && expected.controls.empty())
            return false;
        const auto& saved = it->second;
        return saved.index == expected.index && saved.first == expected.first &&
               saved.end == expected.end && saved.other == expected.other && saved.controls == expected.controls;
    }
    const auto found = shape.privateWrites.find(id);
    if (found == shape.privateWrites.end() || found->second.controls.empty()) return true;
    const auto& guard = found->second;
    if (!guard.index.empty() || shape.activity.stickyEnable.contains(id) || !shape.nodeSegments[id].ends.empty() ||
        node.decodeFamily || !node.decodeFamilies.empty() || shape.boundarySlots.size() != boundaries.size() ||
        core::detail::firrtlProvenanceEnabled()) return false;
    const auto tail = planWriteTail(graph, node.members, merged);
    if (tail.begin == noNode || !privateWriteInputs(graph, std::span(node.members).first(tail.begin), boundaries))
        return false;
    const auto& body = shape.nodes[id];
    return !body.empty() && guard.flushBeforeClose == body.size() - 1 && body.back().code == closeGuard &&
           guard.controls == writeControls(graph, boundaries, shape, tail);
}

GuardedWrites planGuardedWrites(const Graph& graph, const Node& node,
                                const LocalValues& persistent, bool eventTwoLayer, const LocalValues* retained,
                                GuardPurpose purpose, std::size_t segmentMaxOps) {
    const bool lowerEvent = eventTwoLayer && purpose == GuardPurpose::Lowering;
    partition::GuardedWrites plan;
    if (!eventTwoLayer && node.kind != partition::NodeKind::Write) return plan;
    OperationPositions positions;
    positions.reserve(node.members.size());
    for (std::size_t i = 0; i < node.members.size(); ++i)
        positions.emplace(node.members[i], i);
    const auto protectedValue = [&](ValueId value) {
        return persistent.contains(value) || (retained && retained->contains(value));
    };

    std::vector<std::size_t> epochs;
    if (eventTwoLayer) {
        epochs.resize(node.members.size());
        std::size_t epoch = 0;
        for (std::size_t i = 0; i < node.members.size(); ++i) {
            epochs[i] = epoch;
            if ((!lowerEvent || !partition::isWrite(graph.opKind(node.members[i]))) &&
                !simplify::removableLocally(graph, node.members[i]))
                ++epoch;
        }
    }

    std::vector<std::size_t> runForMember;
    for (std::size_t i = 0; i < node.members.size();) {
        const auto begin = i++;
        const auto id = writeGroupId(graph, node.members[begin]);
        if (!id && (!eventTwoLayer || !isWrite(graph.opKind(node.members[begin])))) continue;
        const auto enable = writeEnable(graph, node.members[begin]);
        if (eventTwoLayer && simplify::logicConstant(graph, enable)) continue;
        while (i < node.members.size() && isWrite(graph.opKind(node.members[i])) &&
               (eventTwoLayer || writeGroupId(graph, node.members[i]) == id) &&
               writeEnable(graph, node.members[i]) == enable)
            ++i;
        if (i - begin < 2) continue;
        if (runForMember.empty()) runForMember.resize(node.members.size(), partition::noNode);
        std::fill(runForMember.begin() + begin, runForMember.begin() + i, plan.runs.size());
        plan.runs.push_back({begin, i, id.value_or(-static_cast<int64_t>(enable.index) - 1), enable, {}});
    }

    if (lowerEvent || !plan.runs.empty()) {
        // Owners below runs.size() denote shared guards. The rest encode
        // individual writes by their member position.
        const auto singles = plan.runs.size();
        if (runForMember.empty()) runForMember.resize(node.members.size(), partition::noNode);
        std::unordered_map<OperationId, std::size_t, OperationIdHash> firstWrites;
        for (std::size_t i = 0; i < node.members.size(); ++i) {
            const auto op = node.members[i];
            if (!partition::isWrite(graph.opKind(op))) continue;
            firstWrites.try_emplace(partition::stateDeclaration(graph, op), i);
            if (lowerEvent && runForMember[i] == partition::noNode &&
                !simplify::constantEnable(graph, writeEnable(graph, op)))
                runForMember[i] = singles + i;
        }
        const auto merged = lowerEvent ? shape_detail::planMergedWrites(graph, node, segmentMaxOps)
                                       : shape_detail::MergedWrites{};
        // Propagate only through data uses. A run is one owner, identified
        // by its first write, even when several of its ports use the value.
        using OwnerSet = std::vector<std::size_t>;
        std::vector<OwnerSet> owners(node.members.size());
        for (std::size_t i = 0; i < node.members.size(); ++i) {
            const auto run = runForMember[i];
            if (run != noNode) owners[i].push_back(run < singles ? plan.runs[run].begin : i);
        }
        using ConeKey = std::pair<std::size_t, std::vector<uint32_t>>;
        std::map<ConeKey, std::size_t> blocks;
        const auto share = [&](const OwnerSet& targets, std::size_t member) {
            std::map<uint32_t, ValueId> enables;
            for (const auto target : targets) {
                const auto enable = writeEnable(graph, node.members[target]);
                const auto def = positions.find(graph.valueDef(enable));
                if (def != positions.end() && (def->second >= targets.front() || !owners[def->second].empty()))
                    return false;
                const auto root = canonicalCopyRoot(graph, enable);
                if (simplify::logicConstant(graph, root)) return false;
                // Predicate spelling must be available in this box even if
                // its canonical copy root is across a publication boundary.
                enables.try_emplace(root.index, enable);
            }
            if (enables.size() > 4) return false;
            ConeKey key{targets.front(), {}};
            for (const auto& [id, enable] : enables) key.second.push_back(id);
            const auto [it, inserted] = blocks.try_emplace(std::move(key), plan.shared.size());
            if (inserted) {
                auto& block = plan.shared.emplace_back();
                block.firstTarget = targets.front();
                for (const auto& [id, enable] : enables) block.enables.push_back(enable);
            }
            auto& block = plan.shared[it->second];
            if (block.producers.size() >= 512) return false;
            block.producers.push_back(member);
            for (const auto target : targets)
                if (std::ranges::find(block.targets, target) == block.targets.end())
                    block.targets.push_back(target);
            return true;
        };
        for (std::size_t i = node.members.size(); i-- > 0;) {
            if (runForMember[i] != noNode) continue;
            const auto op = node.members[i];
            const auto kind = graph.opKind(op);
            const auto results = graph.opResults(op);
            if (results.size() != 1 || protectedValue(results.front()) || kind == simplify::fixedPoint)
                continue;
            const auto value = results.front();
            OwnerSet targets;
            const auto owned = [&](const auto& use) {
                const auto user = positions.find(use.operation);
                if (user == positions.end() || user->second <= i || owners[user->second].empty()) return false;
                if (partition::isWrite(graph.opKind(use.operation)) &&
                    (lowerEvent ? use.operandIndex != dataOperand(graph, use.operation)
                                : value == writeEnable(graph, use.operation)))
                    return false;
                for (const auto owner : owners[user->second]) {
                    if (std::ranges::find(targets, owner) != targets.end()) continue;
                    if (targets.size() == (lowerEvent ? 8 : 1)) return false;
                    targets.push_back(owner);
                }
                return true;
            };
            if (!std::ranges::all_of(graph.valueUsers(value), owned) || targets.empty()) continue;
            std::ranges::sort(targets);
            const auto target = targets.front();
            if (eventTwoLayer && (epochs[i] != epochs[target] || epochs[i] != epochs[targets.back()]))
                continue;
            std::size_t mergeSpan = 0;
            if (partition::isRead(kind)) {
                const auto state = partition::stateDeclaration(graph, op);
                const auto first = firstWrites.find(state);
                if (first != firstWrites.end() && first->second < target) {
                    // Earlier ports update only the candidate. Even the last
                    // guard reads the entry value before commitWrite runs.
                    const auto span = merged.find(state);
                    if (span == merged.end() || targets.back() > span->second.last) continue;
                    mergeSpan = span->second.last - span->second.first + 1;
                }
            } else if (operationEffect(graph, op) != OpEffect::Pure) {
                continue;
            }
            if (targets.size() > 1) {
                if (!share(targets, i)) continue;
                plan.sharedValues.insert(value);
            } else {
                const auto run = runForMember[target];
                auto& producers = run < singles ? plan.runs[run].producers : plan.producers[node.members[target]];
                if (run >= singles && producers.size() >= 512) continue;
                producers.push_back(i);
                plan.deferred.insert(value);
            }
            plan.requiredMergeSpan = std::max(plan.requiredMergeSpan, mergeSpan);
            owners[i] = std::move(targets);
        }
        // A shared input dominates its consumers. At the same insertion
        // point its enable set is either identical or a strict superset.
        std::ranges::stable_sort(plan.shared, [](const auto& a, const auto& b) {
            return a.firstTarget != b.firstTarget ? a.firstTarget < b.firstTarget : a.enables.size() > b.enables.size();
        });
        for (auto& block : plan.shared) std::ranges::reverse(block.producers);
        for (auto& run : plan.runs) std::ranges::reverse(run.producers);
        for (auto& [_, producers] : plan.producers) std::ranges::reverse(producers);
        if (lowerEvent) return plan;
    }

    for (std::size_t i = 0; i < node.members.size(); ++i) {
        const auto write = node.members[i];
        if (!partition::isWrite(graph.opKind(write)) ||
            (!runForMember.empty() && runForMember[i] != partition::noNode)) continue;
        auto consumer = write;
        auto consumerIndex = i;
        auto slot = dataOperand(graph, write);
        auto candidate = graph.opOperands(write)[slot];
        std::vector<std::size_t> producers;
        while (graph.valueWidth(candidate) >= 128 && !protectedValue(candidate)) {
            const auto users = graph.valueUsers(candidate);
            const auto def = graph.valueDef(candidate);
            if (users.size() != 1 || users.front().operation != consumer ||
                users.front().operandIndex != slot || !positions.contains(def) ||
                positions.at(def) >= positions.at(consumer))
                break;
            const auto kind = graph.opKind(def);
            if (kind != grh::op::assign && kind != grh::op::concat &&
                kind != grh::op::arrayCreate && kind != grh::op::combArrayUpdate &&
                kind != grh::op::replicate && kind != grh::op::mux)
                break;
            if (eventTwoLayer && epochs[positions.at(def)] != epochs[consumerIndex])
                break;
            // These pure producers consume already sampled values. In
            // particular, their state reads stay in the original position.
            producers.push_back(positions.at(def));
            plan.deferred.insert(candidate);
            if (kind != grh::op::assign) break;
            consumer = def;
            consumerIndex = positions.at(def);
            slot = 0;
            candidate = graph.opOperands(def).front();
        }
        if (!producers.empty()) {
            std::ranges::reverse(producers);
            plan.producers.emplace(write, std::move(producers));
        }
    }
    return plan;
}

namespace {

bool canUnbranchProducers(const Graph& graph, std::span<const OperationId> operations,
                          std::span<const std::size_t> producers, OperationId pending = {}) {
    if (producers.size() > 4) return false;
    const auto scalar = [&](ValueId value) {
        const auto type = graph.valueLogicalType(value);
        return type.shape.empty() && type.kind == ValueType::Logic &&
               type.domain == LogicDomain::TwoState && type.width <= 64;
    };
    for (const auto index : producers) {
        const auto op = operations[index];
        const auto kind = graph.opKind(op);
        const auto args = graph.opOperands(op);
        if (kind == grh::op::div || kind == grh::op::mod || isCall(kind) ||
            kind == grh::op::combArrayUpdate || kind == grh::op::arrayCreate ||
            !std::ranges::all_of(args, scalar) || !std::ranges::all_of(graph.opResults(op), scalar))
            return false;
        if (isRead(kind)) {
            const auto state = stateDeclaration(graph, op);
            if (state == pending) return false;
            const auto type = grh::stateLogicalType(graph, state);
            if (args.size() > type.shape.size()) return false;
            for (std::size_t axis = 0; axis < args.size(); ++axis) {
                const auto extent = type.shape[axis];
                const auto constant = transform::detail::boundedConstantIndex(graph, args[axis]);
                if (!(constant && *constant < static_cast<uint64_t>(extent)) &&
                    !provenUnsignedInBounds(graph, args[axis], extent)) return false;
            }
        } else if (operationEffect(graph, op) != OpEffect::Pure) {
            return false;
        }
    }
    return true;
}

bool arrayWrite(const Graph& graph, const States& states, OperationId op) {
    return partition::isWrite(graph.opKind(op)) &&
        !states.at(partition::stateDeclaration(graph, op)).type.shape.empty();
}

std::vector<Statement> arrayWrites(const Graph& graph, const Lowering& lowering,
                                  std::span<const OperationId> operations, bool nba,
                                  std::size_t maxFunctionOps, bool sharedEnable,
                                  std::span<const LocalMember> rewrites, bool eventTwoLayer) {
    const auto direct = [&](std::size_t index) {
        return !rewrites.empty() && rewrites[index].directArrayWrite;
    };
    const auto plan = [&](std::size_t index) {
        const auto op = operations[index];
        ArrayWriteRow row;
        const auto args = graph.opOperands(op);
        const bool latch = graph.opKind(op) == sim::op::latchWritePort;
        const bool skipFire = !nba && !latch;
        row.names.reserve(args.size());
        row.indices.resize(args.size());
        for (std::size_t slot = 0; slot < args.size(); ++slot) {
            if ((skipFire && slot == 0) || (sharedEnable && slot == (latch ? 0 : 1))) {
                row.names.emplace_back();
                continue;
            }
            auto name = lowering.value(args[slot]);
            if (const auto cell = storageCell(name)) {
                row.names.push_back(arrayWriteOperand(cell->pool, slot));
                row.indices[slot] = cell->index;
            } else {
                row.names.push_back(std::move(name));
            }
        }
        row.body = lowering.write(op, nba, row.names, {}, sharedEnable, direct(index));
        return row;
    };
    std::vector<Statement> statements;
    std::size_t irregularBegin = 0;
    const auto flushIrregular = [&](std::size_t end) {
        while (irregularBegin < end) {
            if (eventTwoLayer) {
                const auto index = irregularBegin++;
                const auto op = operations[index];
                statements.push_back({op, lowering.write(op, nba, {}, {}, sharedEnable, direct(index))});
                continue;
            }
            const auto limit = std::min(maxFunctionOps, end - irregularBegin);
            std::size_t count = 0;
            std::string body;
            for (; count < limit; ++count) {
                const auto index = irregularBegin + count;
                auto write = lowering.write(operations[index], nba, {}, {}, sharedEnable, direct(index));
                body += write;
            }
            statements.push_back(arrayWriteBatch(operations.subspan(irregularBegin, count), std::move(body)));
            irregularBegin += count;
        }
    };
    // An enclosing enable splits otherwise regular tables into shorter runs.
    const std::size_t minRows = sharedEnable ? 2 : 8;
    for (std::size_t begin = 0; begin < operations.size();) {
        std::vector<ArrayWriteRow> rows;
        rows.push_back(plan(begin));
        std::size_t end = begin + 1;
        for (; end < operations.size(); ++end) {
            auto next = plan(end);
            if (next.names != rows.front().names || next.body != rows.front().body) break;
            rows.push_back(std::move(next));
        }
        if (rows.size() >= minRows) {
            flushIrregular(begin);
            // Hoist invariant slots out of the table. Other slots read the
            // indicated typed storage cells in the original write order.
            std::vector<std::size_t> columns;
            auto names = rows.front().names;
            const auto args = graph.opOperands(operations[begin]);
            for (std::size_t slot = 0; slot < names.size(); ++slot) {
                if (names[slot].empty()) continue; // The node or enclosing group handles this predicate.
                const auto first = rows.front().indices[slot];
                if (std::ranges::all_of(rows, [&](const ArrayWriteRow& row) { return row.indices[slot] == first; })) {
                    names[slot] = lowering.value(args[slot]);
                } else {
                    const auto cell = storageCell(lowering.value(args[slot]));
                    names[slot] = arrayWriteOperand(cell->pool, columns.size());
                    columns.push_back(slot);
                }
            }
            const auto write = lowering.write(operations[begin], nba, names, {}, sharedEnable, direct(begin));
            const auto batch = operations.subspan(begin, rows.size());
            auto loop = arrayWriteLoop(rows, columns, write);
            if (eventTwoLayer)
                statements.push_back({batch.front(), "{\n" + loop + "}\n", {batch.begin() + 1, batch.end()}});
            else
                statements.push_back(arrayWriteBatch(batch, std::move(loop)));
            irregularBegin = end;
        }
        begin = end;
    }
    flushIrregular(operations.size());
    return statements;
}

void appendBlock(ActivityPlan::Blocks& targets, std::size_t block)
{
    if (targets.empty() || targets.back() != block) targets.push_back(block);
}

bool immutable(const Graph& graph, ValueId value, const ValueNames& strings)
{
    const auto def = graph.valueDef(value);
    return (def && graph.opKind(def) == grh::op::constant) || strings.contains(value);
}

// Scan in topological order. Only persistent, nonconstant slots can wake
// another block. The initial full scan also populates all constant slots.
void planBlockReaders(const Graph& graph, const Schedule& schedule, std::span<const OperationId> operations,
                      std::size_t blockSize, const ValueNames& strings,
                      ActivityPlan::ValueBlocks& values, ActivityPlan::StateBlocks& reads,
                      std::span<const std::size_t> blockIds = {})
{
    if (operations.empty()) return;
    OperationPositions blocks, states;
    for (std::size_t i = 0; i < schedule.states.size(); ++i)
        states.emplace(schedule.states[i].declaration, i);
    for (std::size_t i = 0; i < operations.size(); ++i) {
        const auto op = operations[i];
        const auto block = blockIds.empty() ? i / blockSize : blockIds[i];
        blocks.emplace(op, block);
        if (isRead(graph.opKind(op))) {
            const auto state = states.at(stateDeclaration(graph, op));
            appendBlock(reads[state], block);
        }
        for (const auto value : graph.opOperands(op)) {
            if (immutable(graph, value, strings)) continue;
            const auto it = blocks.find(graph.valueDef(value));
            if (it == blocks.end() || it->second != block)
                appendBlock(values[value], block);
        }
    }
}

struct EventScopes {
    EventLayout layout;
    std::vector<std::size_t> ids, starts;
};

void planEventBlocks(const Graph& graph, const Schedule& schedule, std::size_t blockSize, Shape& shape,
                     EventScopes& scopes, bool instrumented)
{
    const auto& operations = schedule.cones.event;
    auto& activity = shape.activity;
    if (!activity.eventTwoLayer || operations.size() <= blockSize) return;
    for (const auto op : operations) {
        const auto kind = graph.opKind(op);
        if (kind != sim::op::edgeDetect && !isRead(kind) && operationEffect(graph, op) != OpEffect::Pure)
            return;
    }
    activity.eventBlockCount = 1 + (operations.size() - 1) / blockSize;
    auto order = std::span<const OperationId>(operations);
    if (schedule.simThreads > 1 && !schedule.stateCut && !instrumented) {
        scopes.layout = eventLayout(graph, schedule);
        order = scopes.layout.order;
        std::size_t begin = 0, id = 0;
        for (auto end : scopes.layout.ends) {
            // Private ranges never share a dirty word, including partial tails.
            constexpr auto line = 8 * activityWordBits;
            id = (id + line - 1) / line * line;
            const auto first = id;
            while (begin < end) {
                scopes.starts.push_back(begin);
                const auto count = std::min(blockSize, end - begin);
                scopes.ids.insert(scopes.ids.end(), count, id++);
                begin += count;
            }
            activity.eventLanes.push_back({first / activityWordBits, id - first});
        }
        scopes.starts.push_back(begin);
        activity.eventBlockCount = id;
    }
    planBlockReaders(graph, schedule, order, blockSize, shape.stringLiterals,
                     activity.eventValueBlocks, activity.eventStateBlocks, scopes.ids);
}

void planOutputBlocks(const Graph& graph, const Schedule& schedule, std::span<const Port> ports,
                      std::size_t blockSize, Shape& shape)
{
    const auto& operations = schedule.cones.output;
    auto& activity = shape.activity;
    if (!activity.eventTwoLayer || schedule.cones.activityDrivenOutputs ||
        (operations.size() <= blockSize && ports.size() <= blockSize)) return;
    for (const auto op : operations) {
        const auto kind = graph.opKind(op);
        if (!isRead(kind) && operationEffect(graph, op) != OpEffect::Pure) return;
        if ((kind == sim::op::systemFunction || kind == grh::op::systemFunction) &&
            grh::systemFunctionEffect(graph, op) != "pure") return;
    }
    activity.outputBlockCount = operations.empty() ? 0 : 1 + (operations.size() - 1) / blockSize;
    activity.afterOutputBatchCount = ports.empty() ? 0 : 1 + (ports.size() - 1) / blockSize;
    planBlockReaders(graph, schedule, operations, blockSize, shape.stringLiterals,
                     activity.outputValueBlocks, activity.outputStateBlocks);
    // afterOutput emits exactly one statement per port in this order, including inouts.
    for (std::size_t i = 0; i < ports.size(); ++i) {
        const auto value = ports[i].value;
        if (!immutable(graph, value, shape.stringLiterals))
            appendBlock(activity.outputPortBlocks[value], i / blockSize);
    }
    for (const auto op : operations)
        for (const auto value : graph.opResults(op))
            if (activity.hasOutputDirty(value)) activity.outputDefinitions.insert(value);
}

void accountArithmeticWidth(Shape& shape, const Graph& graph, OperationId op) {
    const auto kind = graph.opKind(op);
    if (kind != grh::op::mul && kind != grh::op::div && kind != grh::op::mod) return;
    const auto args = graph.opOperands(op);
    const auto a = graph.valueLogicalType(args[0]);
    if (a.kind != ValueType::Logic) return;
    const auto b = graph.valueLogicalType(args[1]);
    const auto width = std::max({a.valueWidth(), b.valueWidth(), graph.valueWidth(graph.opResults(op).front())});
    // Clang can represent wider values, but lowering these operators can exhaust memory.
    if (largeWidth(width))
        throw std::invalid_argument("GRHSIM _BitInt mul/div/mod width " + number(width) +
            " exceeds the arithmetic limit of " + number(emit::nativeWidthLimit) +
            " bits at " + graph.operationDisplayName(op));
    // Signed division and remainder widen by one bit for min / -1.
    if (kind != grh::op::mul && a.isSigned && b.isSigned)
        shape.maxNativeWidth = std::max(shape.maxNativeWidth, width + 1);
}

void planTaskBytes(ActivityPlan& activity, const MTaskSchedule& plan) {
    const auto count = activity.slots.size();
    const auto padded = (count + activityWordBits - 1) / activityWordBits * (activityWordBits / 8);
    auto& index = activity.byteBySlot;
    auto& parts = activity.taskBytes;
    index.resize(count);
    parts.resize(padded);
    std::vector<std::vector<const MTask*>> lanes(plan.simThreads);
    for (const auto& task : plan.tasks) {
        lanes.at(task.thread).push_back(&task);
        const auto end = task.slotBegin + task.slotCount;
        for (auto slot = task.slotBegin; slot < end;) {
            const auto stop = std::min(end, (slot / 8 + 1) * 8);
            auto part = slot / 8;
            if (slot % 8) {
                part = parts.size();
                parts[index[slot - 1]].next = part;
                parts.emplace_back();
            }
            parts[part].mask = ((1u << (stop - slot)) - 1u) << (slot % 8);
            std::fill(index.begin() + slot, index.begin() + stop, part);
            slot = stop;
        }
    }
    // Tasks can migrate between samples. Keep each independently aligned
    // even when the static home lane is shared by adjacent tasks.
    std::size_t offset = 0;
    for (const auto& lane : lanes) {
        for (const auto* task : lane) {
            offset = (offset + 63) / 64 * 64;
            for (auto slot = task->slotBegin; slot < task->slotBegin + task->slotCount; slot = (slot / 8 + 1) * 8)
                parts[index[slot]].offset = offset++;
        }
    }
    for (auto b = (count + 7) / 8; b < padded; ++b) parts[b].offset = offset++;
}

// At a settled input boundary the only signal allowed to change without
// p_input is a port read exclusively by detectors. Derived signals are
// stable until Compute requests a fresh sample.
std::optional<Shape::PrimaryClock> planPrimaryClock(
    const Graph& graph, const Schedule& schedule, const Shape& shape,
    std::span<const std::string> ports, const ValueNames& cells, const ValueNames& eventNames)
{
    const auto& activity = shape.activity;
    const auto& events = schedule.cones.event;
    if (!activity.eventTwoLayer || activity.observableEventPulses || activity.perfCounters ||
        activity.eventBlockCount || events.empty() || !graph.inoutPorts().empty()) return {};
    Shape::PrimaryClock clock;
    ValueId input;
    std::size_t fanout = 0;
    for (const auto& [op, slot] : shape.eventDetectorSlots) {
        const auto pin = graph.opOperands(op).front();
        if (!graph.valueIsInput(pin) || graph.valueDef(pin) || graph.valueIsOutput(pin) ||
            graph.valueWidth(pin) != 1 || graph.valueSigned(pin) || activity.hasOutputDirty(pin) ||
            graph.valueDomain(pin) != LogicDomain::TwoState ||
            readAttribute<std::string>(graph, op, "edge") != "posedge") continue;
        const auto users = graph.valueUsers(graph.opResults(op).front()).size();
        if (input && users <= fanout) continue;
        if (std::ranges::any_of(graph.valueUsers(pin), [&](const auto& use) {
                return graph.opKind(use.operation) != sim::op::edgeDetect;
            })) continue;
        fanout = users;
        input = pin;
    }
    if (!input) return {};

    // Project each fire OR onto the two primary transitions. This includes
    // persistent combined triggers used by calls and delayed commits.
    std::unordered_map<ValueId, unsigned, ValueIdHash> pulses;
    OperationId falling;
    for (const auto op : events) {
        const auto kind = graph.opKind(op);
        const auto args = graph.opOperands(op);
        unsigned mask = 0;
        if (kind == sim::op::edgeDetect) {
            if (pulses.contains(args.front())) return {};
            if (args.front() == input) {
                const auto edge = readAttribute<std::string>(graph, op, "edge");
                if (edge == "posedge") mask = 1;
                else if (edge == "negedge") {
                    mask = 2;
                    falling = op;
                } else return {};
                clock.history += edgeHistory(op) + " = level;\n";
            }
        } else {
            if ((!isRead(kind) && operationEffect(graph, op) != OpEffect::Pure) || isInputSample(graph, op))
                return {};
            if (std::ranges::none_of(args, [&](ValueId arg) { return pulses.contains(arg); })) continue;
            if (kind != grh::op::bitOr || args.size() != 2 ||
                !pulses.contains(args[0]) || !pulses.contains(args[1])) return {};
            mask = pulses.at(args[0]) | pulses.at(args[1]);
        }
        const auto result = graph.opResults(op).front();
        pulses.emplace(result, mask);
        if (const auto it = eventNames.find(result); it != eventNames.end()) {
            if (kind == sim::op::edgeDetect && mask == 1) clock.rising = it->second;
            else if (kind == sim::op::edgeDetect && mask == 2) clock.falling = it->second;
            else {
                constexpr const char* expressions[] = {"0", "level", "!level", "1"};
                clock.history += it->second + " = " + expressions[mask] + ";\n";
            }
        }
    }
    if (clock.rising.empty() || (falling && clock.falling.empty())) return {};

    // Read the normalized private slots as the last input image. Fold scalar
    // differences into a single word without comparing padding or object bytes.
    std::string changed = "0ULL";
    std::size_t i = 0;
    for (const auto& port : graph.inputPorts()) {
        const auto& member = ports[i++];
        const auto type = graph.valueLogicalType(port.value);
        if (type.kind != ValueType::Logic || !type.shape.empty()) return {};
        if (port.value == input) {
            if (type.width != 1 || type.isSigned) return {};
            clock.port = member;
            clock.cell = cells.at(input);
        } else {
            const auto next = clean(member, type);
            changed += " | static_cast<std::uint64_t>(" + next +
                       (type.width > 64 ? " != " : " ^ ") + cells.at(port.value) + ")";
        }
    }
    if (clock.port.empty()) return {};
    clock.unchanged = "(" + changed + ") == 0";

    // Defer only the original, single-input direct-clock case.
    if (events.size() != (falling ? 2u : 1u)) return clock;

    // Only register writes may execute in the deferred prefix. Stop at
    // clocked state, but walk all combinational paths from outputs to reads.
    // Latches, other event sources and external effects fail closed.
    std::unordered_set<OperationId, OperationIdHash> written;
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind == sim::op::latchWritePort || operationEffect(graph, op) == OpEffect::External ||
            kind == sim::op::systemFunction || kind == sim::op::dpicCall || kind == sim::op::systemTask)
            return clock;
        if (!sim::isWriter(kind)) continue;
        const auto trigger = graph.valueDef(graph.opOperands(op).front());
        if (!trigger || graph.opKind(trigger) != sim::op::edgeDetect) return clock;
        if (trigger == falling) written.insert(stateDeclaration(graph, op));
    }
    ValueSet seen;
    std::vector<ValueId> work;
    for (const auto& port : graph.outputPorts()) work.push_back(port.value);
    while (!work.empty()) {
        const auto value = work.back();
        work.pop_back();
        const auto op = graph.valueDef(value);
        if (!op || !seen.insert(value).second) continue;
        if (isRead(graph.opKind(op)) && written.contains(stateDeclaration(graph, op))) return clock;
        for (const auto operand : graph.opOperands(op)) work.push_back(operand);
    }
    clock.defer = true;
    return clock;
}

std::optional<ActivityPlan::HotPlan> buildHotPlan(const Graph& graph, const Schedule& schedule,
                                                  const ActivityPlan& activity,
                                                  const guide::Model* guideModel,
                                                  bool dynamicCounts, bool elidePerfCounters,
                                                  bool sampleState, bool gsimByteDispatch) {
    const bool isHierCut = schedule.stateCut && schedule.stateCut->hierarchical;
    if (!guideModel || guideModel->sampleCount() == 0 || !gsimByteDispatch || !activity.eventTwoLayer ||
        dynamicCounts || !elidePerfCounters || sampleState || (schedule.stateCut && !isHierCut) ||
        (isHierCut && !core::generationFlag("hier-hot-plan", true)) ||
        core::detail::firrtlProvenanceEnabled() || !core::generationFlag("hot-classify", true))
        return std::nullopt;

    const bool enableDirect = core::generationFlag("direct-fast", true);
    const bool enableGuarded = core::generationFlag("guarded-groups", true);
    const bool enablePull = !isHierCut && core::generationFlag("pull-edges", schedule.cacheGroups > 1) && schedule.cacheGroups > 1;
    if (!enableDirect && !enableGuarded && !enablePull) return std::nullopt;

    const std::size_t nodeCount = schedule.nodes.size();
    const std::size_t slotCount = schedule.compute.size();
    if (nodeCount == 0 || slotCount != nodeCount) return std::nullopt;

    // 1. Identify canonical dominant detector (single-detector Gate with highest node count > 31).
    std::unordered_map<OperationId, std::size_t, OperationIdHash> detFreq;
    for (std::size_t n = 0; n < nodeCount; ++n) {
        const auto& ev = schedule.nodes[n].snEvent;
        if (ev && ev->kind == EventKind::Gate && ev->detectors.size() == 1)
            ++detFreq[ev->detectors.front()];
    }
    OperationId dominantDet{};
    std::size_t maxFreq = 31;
    for (const auto& [det, cnt] : detFreq) {
        if (cnt > maxFreq) {
            maxFreq = cnt;
            dominantDet = det;
        }
    }
    if (!dominantDet) return std::nullopt;

    // 2. Map slots -> MTask & CCD, and compute directed Fast reachability on projected MTask DAG.
    const std::size_t taskCount = schedule.mtasks ? schedule.mtasks->tasks.size() : 1;
    const std::size_t ccdCount = schedule.cacheGroups > 1 ? schedule.cacheGroups : 1;
    const std::size_t ccdSize = std::max<std::size_t>(1, schedule.simThreads / ccdCount);
    std::vector<std::uint32_t> ownerTask(slotCount, 0);
    std::vector<std::uint32_t> taskCcd(taskCount, 0);
    if (schedule.mtasks) {
        for (const auto& task : schedule.mtasks->tasks) {
            std::fill_n(ownerTask.begin() + task.slotBegin, task.slotCount, static_cast<std::uint32_t>(task.id));
            taskCcd[task.id] = static_cast<std::uint32_t>(std::min(ccdCount - 1, task.thread / ccdSize));
        }
    }
    const std::size_t reachWords = (taskCount + 63) / 64;
    std::vector<std::uint64_t> fastReaches(taskCount * reachWords, 0);
    const auto setReach = [&](std::size_t p, std::size_t c) {
        fastReaches[p * reachWords + (c >> 6)] |= std::uint64_t{1} << (c & 63);
    };
    const auto isReach = [&](std::size_t p, std::size_t c) -> bool {
        return p < c && ((fastReaches[p * reachWords + (c >> 6)] >> (c & 63)) & 1ULL) != 0;
    };
    if (schedule.mtasks && taskCount > 1) {
        std::vector<bool> keepAll(taskCount, true);
        const auto pred = projectMTaskPredecessors(graph, schedule, keepAll);
        // Compute transitive reachability in reverse topological order (p -> c).
        std::vector<std::vector<std::size_t>> succ(taskCount);
        for (std::size_t c = 0; c < taskCount; ++c)
            for (const auto p : pred[c]) succ[p].push_back(c);
        for (std::size_t p = taskCount; p-- > 0;) {
            auto* rowP = &fastReaches[p * reachWords];
            for (const auto c : succ[p]) {
                setReach(p, c);
                const auto* rowC = &fastReaches[c * reachWords];
                for (std::size_t w = 0; w < reachWords; ++w) rowP[w] |= rowC[w];
            }
        }
    }

    // 3. Collect per-node backward arrival, incoming notification signatures, and purity (D1-D5).
    std::vector<bool> hasIncomingBackward(nodeCount, false);
    std::vector<bool> hasFilterOrSticky(nodeCount, false);
    std::vector<bool> hasInternalReactiv(nodeCount, false);
    for (const auto& [n, _] : activity.stickyEnable)
        if (n < nodeCount) hasFilterOrSticky[n] = true;

    struct SigEntry {
        std::uint64_t kindAndId; // bit63: 0=value, 1=state; bit62: backward; bit61: filtered/leaf
        auto operator<=>(const SigEntry&) const = default;
    };
    std::vector<std::vector<SigEntry>> incomingSigs(nodeCount);
    const std::size_t numPhysBytes = activity.taskBytes.empty()
        ? ((slotCount + activityWordBits - 1) / activityWordBits) * 8
        : activity.taskBytes.size();

    for (std::size_t b = 0; b < schedule.boundaries.size(); ++b) {
        const auto& row = activity.values[b];
        const bool filtered = activity.valueFilters.contains(b);
        const auto prod = schedule.boundaries[b].producer;
        const auto prodByte = prod != noNode ? activity.byteIndex(activity.slots[prod]) : noNode;
        for (const auto& wm : activity.valueMasks(b)) {
            const auto base = wm.word * activityWordBits;
            for (auto bits = wm.mask; bits; bits &= bits - 1) {
                const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
                const auto slot = base + bit;
                if (slot >= slotCount) continue;
                const auto c = schedule.compute[slot];
                const bool bwd = ((wm.backward >> bit) & 1ULL) != 0;
                if (bwd) hasIncomingBackward[c] = true;
                if (filtered) hasFilterOrSticky[c] = true;
                if (prodByte != noNode && activity.byteIndex(slot) == prodByte)
                    hasInternalReactiv[c] = true;
                const std::uint64_t key = static_cast<std::uint64_t>(b) |
                    (bwd ? (UINT64_C(1) << 62) : 0ULL) | (filtered ? (UINT64_C(1) << 61) : 0ULL);
                incomingSigs[c].push_back({key});
            }
        }
    }
    for (std::size_t s = 0; s < schedule.states.size(); ++s) {
        const bool filtered = activity.stateFilters.contains(s);
        for (const auto& sw : activity.stateMasks(s)) {
            const auto base = sw.word * activityWordBits;
            for (auto bits = sw.readers | sw.writers; bits; bits &= bits - 1) {
                const auto bit = static_cast<std::size_t>(std::countr_zero(bits));
                const auto slot = base + bit;
                if (slot >= slotCount) continue;
                const auto c = schedule.compute[slot];
                const bool isTop = sw.word < activity.topWordMask.size() &&
                                   ((activity.topWordMask[sw.word] >> bit) & 1ULL) != 0;
                if (isTop) hasIncomingBackward[c] = true;
                if (filtered) hasFilterOrSticky[c] = true;
                const std::uint64_t key = (UINT64_C(1) << 63) | static_cast<std::uint64_t>(s) |
                    (isTop ? (UINT64_C(1) << 62) : 0ULL) | (filtered ? (UINT64_C(1) << 61) : 0ULL);
                incomingSigs[c].push_back({key});
            }
        }
    }
    for (const auto& [writeOp, masks] : activity.leafReaders) {
        for (const auto& sw : masks) {
            const auto base = sw.word * activityWordBits;
            for (auto bits = sw.readers; bits; bits &= bits - 1) {
                const auto slot = base + static_cast<std::size_t>(std::countr_zero(bits));
                if (slot < slotCount) hasFilterOrSticky[schedule.compute[slot]] = true;
            }
        }
    }

    // Intern exact G4 notification signatures (includes snEvent kind/detectors).
    std::map<std::vector<std::uint64_t>, guide::HotId> sigIntern;
    std::vector<guide::HotId> nodeSigId(nodeCount, guide::kNoHotId);
    std::vector<guide::ModelHotNodeDesc> nodeDescs(nodeCount);
    for (std::size_t n = 0; n < nodeCount; ++n) {
        const auto& node = schedule.nodes[n];
        const auto slot = activity.slots[n];
        const auto physByte = activity.byteIndex(slot);
        auto& d = nodeDescs[n];
        d.members = node.members;
        d.staticCost = 4;
        d.taskId = ownerTask[slot];
        d.taskByteId = static_cast<guide::HotId>(physByte);
        d.slotIndex = static_cast<guide::HotId>(slot);
        d.pureCombinational = true;
        d.hasExternalEffect = false;
        const bool isDomOnly = node.snEvent && node.snEvent->kind == EventKind::Gate &&
                               node.snEvent->detectors.size() == 1 &&
                               node.snEvent->detectors.front() == dominantDet;
        d.singleEventDomain = isDomOnly;
        bool pureD1D5 = !node.decodeFamily && node.decodeFamilies.empty() && !activity.stickyEnable.contains(n);
        for (const auto op : node.members) {
            d.staticCost += guideModel->size(op);
            const auto k = graph.opKind(op);
            if (isWrite(k) || sim::isWriter(k) || k == sim::op::dpicCall || k == sim::op::systemTask ||
                k == grh::op::dpicCall || k == grh::op::systemTask || k == sim::op::systemFunction ||
                k == simplify::fixedPoint) {
                pureD1D5 = false;
                d.pureCombinational = false;
                if (k == sim::op::dpicCall || k == sim::op::systemTask || k == grh::op::dpicCall ||
                    k == grh::op::systemTask || k == sim::op::systemFunction)
                    d.hasExternalEffect = true;
            }
        }
        std::uint32_t flags = guide::kHotFlagNone;
        if (pureD1D5) flags |= guide::kHotPureD1D5;
        if (isDomOnly && !hasIncomingBackward[n]) flags |= guide::kHotDominantOnlyGate;
        if (hasFilterOrSticky[n]) flags |= guide::kHotHasStickyOrFilter;
        if (hasInternalReactiv[n]) flags |= guide::kHotHasInternalReactiv;
        d.semanticFlags = flags;
        if (pureD1D5 && !hasFilterOrSticky[n] && !hasInternalReactiv[n] && isDomOnly) {
            auto& sig = incomingSigs[n];
            std::ranges::sort(sig);
            sig.erase(std::unique(sig.begin(), sig.end()), sig.end());
            if (!sig.empty()) {
                std::vector<std::uint64_t> key;
                key.reserve(sig.size() + 2);
                key.push_back(static_cast<std::uint64_t>(dominantDet.index));
                key.push_back(static_cast<std::uint64_t>(d.taskId));
                for (const auto& e : sig) key.push_back(e.kindAndId);
                const auto [it, ins] = sigIntern.try_emplace(std::move(key), static_cast<guide::HotId>(sigIntern.size()));
                nodeSigId[n] = it->second;
                d.notifySignatureId = it->second;
            }
        }
    }

    // 4. Identify unique-producer forward valueFallback rows eligible for PullLine.
    std::vector<std::size_t> fallbackUniqueProducer(activity.valueFallbacks.size(), noNode);
    std::vector<bool> fallbackValidPull(activity.valueFallbacks.size(), true);
    for (std::size_t b = 0; b < schedule.boundaries.size(); ++b) {
        const auto fb = activity.values[b].fallback;
        if (fb == noNode) continue;
        const auto prod = schedule.boundaries[b].producer;
        if (prod == noNode || activity.valueFallbacks[fb].backward) {
            fallbackValidPull[fb] = false;
            continue;
        }
        const auto pSlot = activity.slots[prod];
        const auto pTask = ownerTask[pSlot];
        if (std::ranges::binary_search(activity.valueFallbacks[fb].words, pSlot / activityWordBits,
                                       {}, &ActivityPlan::WordMask::word)) {
            fallbackValidPull[fb] = false;
            continue;
        }
        if (fallbackUniqueProducer[fb] == noNode) fallbackUniqueProducer[fb] = pTask;
        else if (fallbackUniqueProducer[fb] != pTask) fallbackValidPull[fb] = false;
    }

    // 5. Build ModelHotEdgeDesc vector with exact physical tiers & directed fastReachable flags.
    std::vector<guide::ModelHotEdgeDesc> edgeDescs;
    std::vector<std::size_t> edgeToBoundary;
    edgeDescs.reserve(schedule.boundaries.size());
    edgeToBoundary.reserve(schedule.boundaries.size());
    for (std::size_t b = 0; b < schedule.boundaries.size(); ++b) {
        const auto& bnd = schedule.boundaries[b];
        if (bnd.producer == noNode || bnd.consumers.empty()) continue;
        const auto& vrow = activity.values[b];
        const auto pSlot = activity.slots[bnd.producer];
        const auto pTask = ownerTask[pSlot];
        const auto pCcd = taskCcd[pTask];
        guide::ModelHotEdgeDesc ed;
        ed.producerNode = static_cast<std::uint32_t>(bnd.producer);
        ed.boundaryValue = bnd.value;
        ed.producerTaskId = pTask;
        ed.producerCcdId = pCcd;
        ed.fallbackTable = vrow.fallback != noNode;
        const bool notifyOutput = activity.hasOutputDirty(bnd.value) && !activity.outputDefinitions.contains(bnd.value);
        bool hasBwd = false;
        for (const auto& wm : activity.valueMasks(b)) hasBwd |= wm.backward != 0;
        ed.plainStoreEligible = !vrow.eventResample && !notifyOutput && !activity.valueFilters.contains(b) && !hasBwd;

        std::uint64_t remoteCcdMask = 0;
        bool allReachable = true;
        ed.consumerNodes.reserve(bnd.consumers.size());
        ed.consumerTaskIds.reserve(bnd.consumers.size());
        ed.consumerCcdIds.reserve(bnd.consumers.size());
        ed.consumerPushTiers.reserve(bnd.consumers.size());
        ed.consumerFastReachable.reserve(bnd.consumers.size());
        for (const auto c : bnd.consumers) {
            if (c == bnd.producer) continue;
            const auto cSlot = activity.slots[c];
            const auto cTask = ownerTask[cSlot];
            const auto cCcd = taskCcd[cTask];
            const bool reach = (cTask == pTask) ? false : isReach(pTask, cTask);
            if (cTask != pTask && !reach) allReachable = false;
            if (cCcd != pCcd) remoteCcdMask |= UINT64_C(1) << cCcd;
            ed.consumerNodes.push_back(static_cast<std::uint32_t>(c));
            ed.consumerTaskIds.push_back(cTask);
            ed.consumerCcdIds.push_back(cCcd);
            ed.consumerFastReachable.push_back(reach ? 1 : 0);
            if (cTask == pTask) ed.consumerPushTiers.push_back(guide::HotPushTier::SameTask);
            else if (cCcd == pCcd) ed.consumerPushTiers.push_back(guide::HotPushTier::IntraCcdOrdered);
            else ed.consumerPushTiers.push_back(ed.fallbackTable ? guide::HotPushTier::CrossCcdAtomic
                                                                 : guide::HotPushTier::CrossCcdPlane);
        }
        if (ed.consumerNodes.empty()) continue;
        ed.remoteCcds = static_cast<std::uint32_t>(std::popcount(remoteCcdMask));
        ed.allowPull = enablePull && ed.fallbackTable && fallbackValidPull[vrow.fallback] &&
                       allReachable && ed.remoteCcds >= 2;
        if (ed.plainStoreEligible) ed.semanticFlags |= guide::kHotPlainStoreEligible;
        edgeDescs.push_back(std::move(ed));
        edgeToBoundary.push_back(b);
    }

    guide::HotPlanBuildOptions opts;
    opts.workerThreads = static_cast<std::uint32_t>(schedule.simThreads);
    opts.cacheGroups = static_cast<std::uint32_t>(ccdCount);
    opts.enableDirect = enableDirect;
    opts.enableGuardedGroups = enableGuarded;
    opts.enablePull = enablePull;
    opts.preserveSharedHelpers = true;
    opts.hierarchicalIsland = isHierCut;
    opts.maxGuardedMembers = 8;
    opts.maxExtraCodeBytes = 0;

    const auto built = guide::buildHotClassificationProblem(*guideModel, nodeDescs, edgeDescs, opts);
    const auto sol = guide::solveHotClassificationWithBudget(built.problem, static_cast<double>(opts.maxExtraCodeBytes));
    const auto expanded = built.mapping.expandNodeModes(sol);

    // 6. Materialize verified ActivityPlan::HotPlan.
    ActivityPlan::HotPlan hp;
    hp.dominantDetector = dominantDet;
    hp.nodes.resize(nodeCount);
    hp.bytes.resize(numPhysBytes);
    hp.deadWordMask.assign((slotCount + activityWordBits - 1) / activityWordBits, 0ULL);
    hp.guardLeaderSlot.assign(slotCount, noNode);

    for (std::size_t slot = 0; slot < slotCount; ++slot) {
        const auto b = activity.byteIndex(slot);
        hp.bytes[b].ownedMask |= static_cast<std::uint8_t>(1U << (slot % 8));
    }

    // Apply D0 DirectFastPure strictly to verified pure dominant-only nodes.
    if (enableDirect) {
        for (std::size_t n = 0; n < nodeCount; ++n) {
            const auto slot = activity.slots[n];
            hp.nodes[n].task = ownerTask[slot];
            constexpr std::uint32_t kReqD0 = guide::kHotPureD1D5 | guide::kHotDominantOnlyGate;
            if (expanded[n] == cost::ExecutionMode::DirectFastPure &&
                (nodeDescs[n].semanticFlags & kReqD0) == kReqD0) {
                hp.nodes[n].mode = ActivityPlan::HotMode::DirectFastPure;
                hp.nodes[n].direct = ActivityPlan::DirectKind::DominantOnly;
                hp.nodes[n].permanentlyDeadActivity = true;
                const auto b = activity.byteIndex(slot);
                hp.bytes[b].permanentlyDirect |= static_cast<std::uint8_t>(1U << (slot % 8));
                hp.deadWordMask[slot / activityWordBits] |= std::uint64_t{1} << (slot % activityWordBits);
                ++hp.directNodes;
            }
        }
    } else {
        for (std::size_t n = 0; n < nodeCount; ++n) hp.nodes[n].task = ownerTask[activity.slots[n]];
    }

    // Apply verified G1-G6 single-byte GuardGroups from contracted Dinic units.
    if (enableGuarded) {
        for (std::size_t u = 0; u < built.mapping.unitMembers.size(); ++u) {
            if (u >= sol.nodeModes.size() || sol.nodeModes[u] != cost::ExecutionMode::GuardedGroup) continue;
            const auto range = built.mapping.unitMembers[u];
            if (range.count < 2 || range.count > 8) continue;
            std::vector<std::size_t> members;
            members.reserve(range.count);
            for (std::uint32_t k = 0; k < range.count; ++k)
                members.push_back(built.mapping.memberNodeIds[range.begin + k]);
            std::ranges::sort(members, {}, [&](std::size_t n) { return activity.slots[n]; });
            const auto firstSlot = activity.slots[members.front()];
            const auto physByte = activity.byteIndex(firstSlot);
            const auto task = ownerTask[firstSlot];
            const auto sigId = nodeSigId[members.front()];
            bool legal = (sigId != guide::kNoHotId);
            std::uint8_t mask = 0;
            for (std::size_t k = 0; legal && k < members.size(); ++k) {
                const auto n = members[k];
                const auto s = activity.slots[n];
                if (s != firstSlot + k || activity.byteIndex(s) != physByte || ownerTask[s] != task ||
                    nodeSigId[n] != sigId || hp.nodes[n].mode != ActivityPlan::HotMode::EventDriven ||
                    (nodeDescs[n].semanticFlags & (guide::kHotHasStickyOrFilter | guide::kHotHasInternalReactiv)) != 0 ||
                    (nodeDescs[n].semanticFlags & (guide::kHotPureD1D5 | guide::kHotDominantOnlyGate)) !=
                        (guide::kHotPureD1D5 | guide::kHotDominantOnlyGate)) {
                    legal = false;
                } else {
                    mask |= static_cast<std::uint8_t>(1U << (s % 8));
                }
            }
            if (!legal) continue;
            const auto groupId = static_cast<std::uint32_t>(hp.groups.size());
            const auto leaderBit = static_cast<std::uint8_t>(1U << (firstSlot % 8));
            hp.groups.push_back({task, static_cast<std::uint32_t>(firstSlot),
                                 static_cast<std::uint32_t>(members.size()),
                                 static_cast<std::uint32_t>(physByte), leaderBit, mask});
            hp.bytes[physByte].guardLeaders |= leaderBit;
            hp.bytes[physByte].guardFollowers |= static_cast<std::uint8_t>(mask & ~leaderBit);
            for (std::size_t k = 0; k < members.size(); ++k) {
                const auto n = members[k];
                const auto s = activity.slots[n];
                hp.nodes[n].mode = ActivityPlan::HotMode::GuardedGroup;
                hp.nodes[n].group = groupId;
                if (k > 0) hp.guardLeaderSlot[s] = firstSlot;
            }
            ++hp.guardedGroups;
            hp.guardedMembers += members.size();
        }
    }

    for (auto& hb : hp.bytes) {
        hb.liveActivity = static_cast<std::uint8_t>(hb.ownedMask & ~hb.permanentlyDirect & ~hb.guardFollowers);
        if (hb.ownedMask != 0 && hb.liveActivity == 0) ++hp.deadBytes;
    }

    // Record Dinic-selected Pull fallback rows.
    if (enablePull) {
        for (std::size_t ei = 0; ei < edgeDescs.size(); ++ei) {
            const auto dg = built.mapping.edgeToDeliveryGroup[ei];
            if (dg == guide::kNoHotId || dg >= sol.deliveryModes.size()) continue;
            if (sol.deliveryModes[dg] == cost::DeliveryKind::PullGeneration) {
                const auto b = edgeToBoundary[ei];
                hp.pullBoundaries.insert(b);
                if (activity.values[b].fallback != noNode)
                    hp.pullFallbackRows.insert(activity.values[b].fallback);
            }
        }
    }

    if (hp.directNodes == 0 && hp.guardedGroups == 0 && hp.pullFallbackRows.empty())
        return std::nullopt;
    return hp;
}

Shape planStorageAndScopes(const Design& design, const Graph& graph, const Schedule& schedule,
                                         std::size_t threads, std::size_t maxFunctionOps, std::size_t segmentMaxOps,
                                         bool dynamicCounts, const LocalPlan* localPlan, bool preciseRoundContinuation,
                                         bool activityWordRegisters, bool elidePerfCounters, bool segmentLargeSupernodes,
                                         bool sampleState, bool gsimByteDispatch, const Boundaries& boundaries,
                                         ActivityPlan::StickyEnables enables, bool backdoor,
                                         std::string_view publicTop, const guide::Model* guideModel) {
    if (maxFunctionOps == 0 || segmentMaxOps == 0)
        throw std::invalid_argument("F54 function operation limits must be positive");
    const bool eventTwoLayer = schedule.partitionMode == PartitionMode::EventTwoLayer;
    if (eventTwoLayer && schedule.cones.activityDrivenOutputs)
        throw std::invalid_argument("event-two-layer requires activityDrivenOutputs=0");
    if (schedule.simThreads > 1 && (!gsimByteDispatch || !eventTwoLayer || !schedule.mtasks))
        throw std::invalid_argument("Multiple simulation threads require event-two-layer MTasks and -dispatch=gsim-byte");
    if (gsimByteDispatch && !eventTwoLayer)
        throw std::invalid_argument("gsim-byte dispatch requires event-two-layer");
    std::unordered_set<OperationId, OperationIdHash> eventDetectors;
    if (eventTwoLayer) {
        for (std::size_t slot = 0; slot < schedule.nodes.size(); ++slot) {
            const auto& event = schedule.nodes[slot].snEvent;
            if (!event || (event->kind == EventKind::Top && !event->detectors.empty()) ||
                (event->kind == EventKind::Gate && (event->detectors.empty() ||
                    std::ranges::adjacent_find(event->detectors, std::greater_equal{}, &OperationId::index) !=
                        event->detectors.end())) ||
                (event->kind != EventKind::Top && event->kind != EventKind::Gate))
                throw std::invalid_argument("Compute node " + number(slot) + " has a missing or invalid sn_event");
            eventDetectors.insert(event->detectors.begin(), event->detectors.end());
        }
        if (!eventDetectors.empty()) {
            const auto identities = collectDetectorIdentities(graph);
            for (const auto detector : eventDetectors) {
                const auto* identity = identities.find(detector);
                if (!identity || identity->representative != detector)
                    throw std::invalid_argument("sn_event references a noncanonical edge detector");
            }
        }
    }
    const auto detectors = [eventTwoLayer](const Node& node) -> const Gate& {
        return eventTwoLayer ? node.snEvent.value().detectors : node.gate;
    };
    Shape shape;
    shape.segmentMaxOps = segmentMaxOps;
    if (eventTwoLayer) shape.stringLiterals = planStringLiterals(graph);
    const auto& stringLiterals = shape.stringLiterals;
    shape.activity = buildActivityPlan(graph, schedule, threads, preciseRoundContinuation, std::move(enables));
    shape.activity.demand = schedule.demand;
    const auto& stickyEnable = shape.activity.stickyEnable;
    EventScopes scopes;
    planEventBlocks(graph, schedule, maxFunctionOps, shape, scopes, dynamicCounts || sampleState);
    const auto& eventOps = scopes.ids.empty() ? schedule.cones.event : scopes.layout.order;
    shape.activity.dynamicCounts = dynamicCounts;
    if (dynamicCounts || !elidePerfCounters || sampleState || !gsimByteDispatch ||
        (schedule.stateCut && !schedule.stateCut->hierarchical)) {
        shape.activity.valueFilters.clear();
        shape.activity.stateFilters.clear();
    } else if (schedule.stateCut && schedule.stateCut->hierarchical) {
        // P7C-4: Keep intra-island valueFilters and non-exported local stateFilters;
        // clear only exported states (which commit via Phase-2 transfer banks).
        const auto& cut = *schedule.stateCut;
        for (auto it = shape.activity.stateFilters.begin(); it != shape.activity.stateFilters.end();) {
            if (it->first < cut.exported.size() && cut.exported[it->first])
                it = shape.activity.stateFilters.erase(it);
            else
                ++it;
        }
    }
    shape.activity.gsimByteDispatch = gsimByteDispatch;
    if (schedule.mtasks) {
        shape.activity.parallel = true;
        shape.activity.taskEnd.reserve(schedule.compute.size());
        for (const auto& task : schedule.mtasks->tasks)
            shape.activity.taskEnd.insert(shape.activity.taskEnd.end(), task.slotCount, task.slotBegin + task.slotCount);
        if (gsimByteDispatch) planTaskBytes(shape.activity, *schedule.mtasks);
        // A whole byte in one MTask is ordered with each of its publishers.
        // Non-atomic external ORs additionally require one publishing task.
        const auto& end = shape.activity.taskEnd;
        auto& ordered = shape.activity.orderedByte;
        ordered.resize((end.size() + 7) / 8);
        std::vector<std::size_t> publisher(ordered.size(), noNode);
        for (std::size_t b = 0; b < ordered.size(); ++b)
            ordered[b] = end[b * 8] >= (b + 1) * 8;
        const auto publish = [&](NodeId u, NodeId v) {
            const auto slot = shape.activity.slots[v];
            const auto byte = slot / 8;
            const auto source = end[shape.activity.slots[u]];
            if (!ordered[byte] || end[slot] == source) return;
            if (publisher[byte] == noNode) publisher[byte] = source;
            else if (publisher[byte] != source) ordered[byte] = false;
        };
        for (const auto& row : schedule.boundaries)
            if (row.producer != noNode)
                for (auto v : row.consumers) publish(row.producer, v);
        for (const auto& state : schedule.states) {
            for (auto writer : state.writers) {
                for (auto v : state.readers) publish(writer, v);
                for (auto v : state.writers) publish(writer, v);
            }
        }
        std::uint32_t rank = 0;
        for (auto op : orderedEffects(graph)) {
            if (graph.opKind(op) == sim::op::systemTask) shape.activity.effectRank.emplace(op, rank);
            ++rank;
        }
    }
    if (auto hp = buildHotPlan(graph, schedule, shape.activity, guideModel,
                               dynamicCounts, elidePerfCounters, sampleState, gsimByteDispatch)) {
        shape.activity.hotPlan = std::move(*hp);
        // Count value boundaries whose comparisons become completely elidable.
        for (std::size_t b = 0; b < schedule.boundaries.size(); ++b) {
            if (schedule.boundaries[b].producer == noNode) continue;
            const auto& row = shape.activity.values[b];
            const bool hadRaw = row.fallback != noNode || !row.words.empty();
            const bool notifyOutput = shape.activity.hasOutputDirty(schedule.boundaries[b].value) &&
                                      !shape.activity.outputDefinitions.contains(schedule.boundaries[b].value);
            if (hadRaw && !row.eventResample && !notifyOutput && !shape.activity.valueNeedsActivity(b))
                ++shape.activity.hotPlan->elidedValueComparisons;
        }
    }
    if (guideModel && guideModel->sampleCount() > 0 && eventTwoLayer && gsimByteDispatch &&
        !dynamicCounts && elidePerfCounters && !sampleState &&
        !core::detail::firrtlProvenanceEnabled() && core::generationFlag("profile-branch-hints", true)) {
        const std::size_t nNodes = schedule.nodes.size();
        shape.activity.nodeWakeBlend.resize(nNodes, 1.0f);
        shape.activity.nodeWakeMax.resize(nNodes, 1.0f);
        simplify::parallelFor(nNodes, threads, [&](std::size_t n) {
            const auto summary = guideModel->summarizeNode(1, schedule.nodes[n].members);
            shape.activity.nodeWakeBlend[n] = static_cast<float>(std::clamp(summary.wakeBlend, 0.0, 1.0));
            shape.activity.nodeWakeMax[n] = static_cast<float>(std::clamp(std::max(summary.wakeBlend, summary.wakeMax), 0.0, 1.0));
        });
    }
    if (gsimByteDispatch) {
        // An enable can already be high before the first edge. No transition is required.
        shape.initializeBytes.emplace_back("active_.fill(0xffU);");
        // For split bytes fill() already applies each owner's valid mask.
        const auto tail = schedule.compute.size() % activityWordBits;
        if (tail && shape.activity.taskBytes.empty()) {
            const auto last = schedule.compute.size() / 8;
            shape.initializeBytes.push_back("active_[" + number(last) + "] = " +
                number((1U << (tail % 8)) - 1U) + "U;");
            for (auto b = last + 1; b % (activityWordBits / 8); ++b)
                shape.initializeBytes.push_back("active_[" + number(b) + "] = 0U;");
        }
        if (shape.activity.hotPlan && shape.activity.taskBytes.empty()) {
            const auto& bytes = shape.activity.hotPlan->bytes;
            for (std::size_t b = 0; b < bytes.size(); ++b) {
                if (bytes[b].ownedMask && bytes[b].liveActivity != bytes[b].ownedMask)
                    shape.initializeBytes.push_back("active_[" + number(b) + "] = " +
                                                    number(bytes[b].liveActivity) + "U;");
            }
        }
    }
    shape.activity.activityWordRegisters = activityWordRegisters && !dynamicCounts &&
        !shape.activity.gsimByteDispatch;
    shape.activity.perfCounters = !elidePerfCounters || dynamicCounts;
    const auto elements = planElements(graph);
    for (const auto& [value, width] : elements) {
        if (graph.opKind(graph.valueDef(value)) == grh::op::concat)
            ++shape.rewrites.elementConcats;
        else
            ++shape.rewrites.elementConversions;
    }
    nameModel(shape, graph, publicTop.empty() ? graph.symbol() : publicTop);
    const auto accountValues = [&](const Graph& scope) {
        for (const auto id : scope.values()) {
            const auto detail = scope.valueLogicalType(id);
            if (detail.domain == LogicDomain::FourState)
                requireTwoState(detail, scope.valueDisplayName(id));
            if (detail.kind == ValueType::Logic && detail.leafWidth() > 64)
                shape.maxNativeWidth = std::max(shape.maxNativeWidth, publicLogicWidth(detail.leafWidth()));
        }
    };
    accountValues(graph);

    shape.nbaOwnerThread = planNbaOwnerThreads(graph, schedule);
    std::optional<SparseCommitPlan> candidateSparsePlan;
    const bool sparseEmitAllowed = eventTwoLayer && schedule.mtasks && schedule.cacheGroups > 1 &&
        !schedule.stateCut && !dynamicCounts && elidePerfCounters && !sampleState &&
        !core::detail::firrtlProvenanceEnabled() && core::generationFlag("sparse-nba-emit", true);
    if (sparseEmitAllowed) {
        auto sp = buildSparseCommitPlan(graph, schedule);
        if (sp.enabled && !sp.empty() && sp.fireValue && verifySparseCommitPlan(graph, schedule, sp)) {
            candidateSparsePlan = std::move(sp);
            if (shape.nbaOwnerThread.size() == schedule.states.size()) {
                for (const auto& entry : candidateSparsePlan->states)
                    shape.nbaOwnerThread[entry.stateIndex] = entry.ownerLane;
            }
        }
    }
    enum class SparseAlignMode : std::uint8_t { None, Ccd, Lane };
    SparseAlignMode sparseAlignMode = SparseAlignMode::Lane;
    if (const char* env = core::generationOption("sparse-state-align"); env && *env) {
        const std::string_view sv(env);
        if (sv == "none" || sv == "0") sparseAlignMode = SparseAlignMode::None;
        else if (sv == "ccd") sparseAlignMode = SparseAlignMode::Ccd;
        else if (sv == "lane") sparseAlignMode = SparseAlignMode::Lane;
    }
    std::vector<std::size_t> sparseAlignOwner(schedule.states.size(), noNode);
    if (candidateSparsePlan && sparseAlignMode != SparseAlignMode::None) {
        for (const auto& entry : candidateSparsePlan->states) {
            sparseAlignOwner[entry.stateIndex] = (sparseAlignMode == SparseAlignMode::Ccd)
                ? static_cast<std::size_t>(entry.ownerCcd)
                : static_cast<std::size_t>(entry.ownerLane);
        }
    }
    const auto order = storageOrder(schedule, shape.nbaOwnerThread);
    States states;
    constexpr auto statePrefix = "grh_state_";
    Storage stateStorage(statePrefix);
    std::vector<std::vector<OperationId>> zeroedInitializers;
    std::size_t statePoolCount = 0;
    const bool emitEvolution = core::generationOption("collect-evolution-db") != nullptr;
    if (backdoor) {
        if (schedule.states.size() > UINT32_MAX)
            throw std::invalid_argument("GRHSIM backdoor state IDs exceed 32 bits");
        auto& plan = shape.backdoor.emplace();
        plan.graph = graph.symbol();
        plan.states.reserve(schedule.states.size());
    }
    if (emitEvolution) {
        if (schedule.states.size() > UINT32_MAX)
            throw std::invalid_argument("GRHSIM Evolution state IDs exceed 32 bits");
        auto& plan = shape.evolution.emplace();
        plan.states.reserve(schedule.states.size());
    }
    std::vector<std::pair<std::size_t, std::size_t>> cells(schedule.states.size());
    std::string previousName;
    for (auto i : order.states) {
        if (schedule.stateCut) stateStorage.selectOwner(schedule.stateCut->transferOwner(i));
        const auto type = grh::stateLogicalType(graph, schedule.states[i].declaration);
        const auto storageTypeName = privateType(type);
        if (!schedule.stateCut && sparseAlignOwner[i] != noNode && type.shape.empty() &&
            type.kind == ValueType::Logic && type.width >= 1 && type.width <= 64) {
            const std::size_t elemBytes = type.width <= 8 ? 1 : type.width <= 16 ? 2 : type.width <= 32 ? 4 : 8;
            stateStorage.alignRun(sparseAlignOwner[i], storageTypeName, elemBytes);
        }
        cells[i] = stateStorage.allocate(storageTypeName, !type.shape.empty() && !smallLeafArray(type));
    }
    const auto logical = graph.metadata("grhsim.bitplane.order");
    if (logical && (shape.waveform || backdoor || sampleState || emitEvolution))
        throw std::invalid_argument("Disable bitplanes with waveform, backdoor, Evolution or state sampling");
    struct View { std::size_t index; unsigned plane; };
    std::unordered_map<std::string, View> views;
    const auto record = [&](const std::string& name, View view) {
        if (!views.emplace(name, view).second)
            throw std::invalid_argument("Duplicate logical state " + name);
    };
    for (std::size_t i = 0; i < schedule.states.size(); ++i) {
        const auto declaration = schedule.states[i].declaration;
        const auto type = grh::stateLogicalType(graph, declaration);
        if (type.kind == ValueType::Logic && type.leafWidth() > 64)
            shape.maxNativeWidth = std::max(shape.maxNativeWidth, type.leafWidth());
        const auto [pool, cell] = cells[i];
        if (shape.backdoor)
            shape.backdoor->states.push_back({statePath(graph, declaration), declaration, type, pool, cell});
        if (shape.evolution && type.kind == ValueType::Logic)
            shape.evolution->states.push_back({graph.operationDisplayName(declaration), type, pool, cell});
        statePoolCount = std::max(statePoolCount, pool + 1);
        StateShape state{type, storageCellName(statePrefix, pool, cell), i};
        states.emplace(declaration, std::move(state));
        addState(shape, graph, declaration, states.at(declaration), pool, zeroedInitializers);
        const auto names = readAttribute<std::vector<std::string>>(graph, declaration, "grhsim.bitplane.names");
        if (names) {
            if (!logical || type.kind != ValueType::Logic || type.isSigned || !type.shape.empty() ||
                names->empty() || names->size() > 64 || std::size_t(type.width) != names->size())
                throw std::invalid_argument("Invalid bitplane view");
            for (unsigned j = 0; j < names->size(); ++j) record((*names)[j], {i, j + 1});
        } else if (logical) {
            record(graph.operationDisplayName(declaration), {i, 0});
        } else {
            addStateDump(shape, graph, declaration, states.at(declaration), pool, cell,
                         previousName, graph.operationDisplayName(declaration), 0);
        }
    }
    if (logical) {
        for (const auto& name : std::get<std::vector<std::string>>(*logical)) {
            const auto [i, plane] = views.at(name);
            const auto decl = schedule.states[i].declaration;
            addStateDump(shape, graph, decl, states.at(decl), cells[i].first, cells[i].second,
                         previousName, name, plane);
            views.erase(name);
        }
        if (!views.empty()) throw std::invalid_argument("Incomplete state dump order");
    }
    if (shape.residualX) {
        for (const auto& state : schedule.states)
            planInitialX(shape, graph, states, state.declaration);
    }
    finishStateDump(shape, graph, statePrefix, statePoolCount);
    if (shape.backdoor) {
        shape.backdoor->poolCount = statePoolCount;
        std::ranges::sort(shape.backdoor->states, {}, [](const auto& state) {
            return std::tie(state.path, state.declaration.index, state.declaration.generation);
        });
    }
    if (shape.evolution) {
        shape.evolution->poolCount = statePoolCount;
        std::ranges::sort(shape.evolution->states, {}, [](const auto& state) {
            return std::tie(state.symbol, state.pool, state.slot);
        });
    }
    if (const auto* path = core::generationOption("bindings")) {
        std::ofstream bindings;
        bindings.exceptions(std::ios::badbit | std::ios::failbit);
        bindings.open(path, std::ios::app);
        for (const auto& entry : schedule.states) {
            const auto& state = states.at(entry.declaration);
            bindings << "cell " << std::quoted(graph.operationDisplayName(entry.declaration)) << ' '
                     << std::quoted(state.member) << ' ' << std::quoted(debugStorageType(state.type)) << '\n';
        }
        bindings.close();
    }
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind == simplify::fixedPoint) {
            // Only bodies owned by this top contribute to its public width guard.
            const auto name = readAttribute<std::string>(graph, op, "bodyGraph").value_or("");
            const auto* body = design.findGraph(name);
            if (!body) throw std::invalid_argument("Missing fixed-point body " + name);
            accountValues(*body);
            for (const auto member : body->operations()) accountArithmeticWidth(shape, *body, member);
            continue;
        }
        if (!partition::isWrite(kind)) {
            accountArithmeticWidth(shape, graph, op);
            continue;
        }
        const auto& state = states.at(partition::stateDeclaration(graph, op));
        if (state.type.shape.empty())
            ++shape.rewrites.scalarChangeCheckedWrites;
        else
            ++shape.rewrites.arrayChangeCheckedWrites;
    }
    // Clear the pools before applying per-declaration initializers.
    Shape statePools;
    stateStorage.declare(statePools);
    if (core::detail::firrtlProvenanceEnabled()) {
        for (std::size_t pool = 0; pool < zeroedInitializers.size(); ++pool) {
            if (zeroedInitializers[pool].empty()) continue;
            auto& provenance = statePools.initialize.at(pool).provenanceOperations;
            for (const auto operation : zeroedInitializers[pool])
                if (std::ranges::find(provenance, operation) == provenance.end())
                    provenance.push_back(operation);
        }
    }
    shape.members = std::move(statePools.members);
    shape.initialize.insert(shape.initialize.begin(),
                            std::make_move_iterator(statePools.initialize.begin()),
                            std::make_move_iterator(statePools.initialize.end()));
    shape.boundaryValues.reserve(schedule.boundaries.size());
    for (const auto& boundary : schedule.boundaries)
        shape.boundaryValues.push_back(boundary.value);

    std::vector<Port> inputs(graph.inputPorts().begin(), graph.inputPorts().end());
    std::vector<Port> outputs(graph.outputPorts().begin(), graph.outputPorts().end());
    for (const auto& port : graph.inoutPorts()) {
        inputs.push_back({port.name + "_in", port.in});
        outputs.push_back({port.name + "_out", port.out});
        outputs.push_back({port.name + "_oe", port.oe});
    }
    planOutputBlocks(graph, schedule, outputs, maxFunctionOps, shape);
    std::unordered_set<std::string> ports;
    if (shape.backdoor)
        ports.insert({"BackdoorStatus", "backdoor_read_logic", "backdoor_write_logic",
                      "backdoor_read_real", "backdoor_write_real", "backdoor_read_string", "backdoor_write_string"});
    ValueNames computeNames, eventNames, outputNames;
    ValueSet initializedConstants;
    std::vector<Statement> constantInitializers;
    Storage persistent("grh_storage_");
    if (schedule.demand) for(auto w : schedule.demand->writers)
        computeNames.emplace(graph.opOperands(w)[2],persistent.add("std::uint64_t"));
    std::vector<std::string> inputMembers;
    inputMembers.reserve(inputs.size());
    for (const auto& port : inputs) inputMembers.push_back(addPublicPort(shape, graph, port, ports, true));
    if (shape.evolution) {
        for (std::size_t idx = 0; idx < inputs.size(); ++idx) {
            const auto type = graph.valueLogicalType(inputs[idx].value);
            if (type.kind != ValueType::Logic || !type.shape.empty() || type.width <= 0)
                continue;
            shape.evolution->inputs.push_back({
                inputs[idx].name,
                inputMembers[idx],
                static_cast<std::uint32_t>(type.width),
            });
        }
    }

    OutputPublications publications;
    std::size_t dirtyOutputs = 0;
    if (schedule.cones.activityDrivenOutputs) {
        // A terminating task or DPI callback can observe the public model
        // before eval has published this evaluation's outputs.
        shape.deferredOutputs = std::ranges::any_of(graph.operations(), [&](OperationId op) {
            return externallyObservesOutputs(graph, op);
        });
        ValueSet decoded;
        for (const auto& family : schedule.decodeFamilies)
            for (const auto& row : family.rows)
                decoded.insert(row.result);
        shape.outputPorts.reserve(outputs.size());
        publications.reserve(outputs.size());
        for (const auto& port : outputs) {
            using Source = Shape::OutputPort::Source;
            const auto member = addPublicPort(shape, graph, port, ports, false);
            const auto def = graph.valueDef(port.value);
            const auto source = !def ? Source::Input :
                schedule.cones.operations.at(def) == partition::Cone::Event ? Source::Event : Source::Compute;
            const auto type = graph.valueLogicalType(port.value);
            auto [entry, inserted] = publications.try_emplace(port.value);
            auto& publication = entry->second;
            if (inserted && shape.deferredOutputs) publication.dirty = dirtyOutputs++;
            const bool direct = !shape.deferredOutputs && publication.direct.empty() && !decoded.contains(port.value) &&
                                publicType(type) == privateType(storageType(graph, port.value, &elements));
            if (direct) {
                publication.direct = member;
                (source == Source::Event ? eventNames : computeNames).emplace(port.value, member);
            } else {
                publication.mirrors.push_back(member);
            }
            shape.outputPorts.push_back({port.value, member, source, direct});
        }
    }

    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto& port = inputs[i];
        const auto type = graph.valueLogicalType(port.value);
        auto [entry, inserted] = computeNames.try_emplace(port.value);
        if (inserted) entry->second = persistent.add(privateType(type));
        const auto publication = publications.find(port.value);
        auto notify = activation(shape.activity, boundaries, port.value);
        if (shape.activity.eventInputs.contains(port.value))
            notify += "need_event_ = true;\n" + shape.activity.dirtyEventValue(port.value);
        notify += shape.activity.dirtyOutputValue(port.value);
        shape.input.push_back({{}, inputCode(inputMembers[i], entry->second, type,
            std::move(notify),
            publication == publications.end() ? nullptr : &publication->second,
            publication != publications.end() && !publication->second.direct.empty()), {}, port.value});
    }
    const auto storeDecodeFamily = [&](std::size_t id) {
        const auto& family = schedule.decodeFamilies.at(id);
        for (const auto& row : family.rows) {
            const auto [entry, inserted] = computeNames.try_emplace(row.result);
            if (!inserted)
                throw std::logic_error("Decoder result already has a Compute storage slot");
            entry->second = persistent.add("std::uint8_t");
        }
        ++shape.rewrites.decodeFamilies;
        shape.rewrites.decodeComparisons += family.rows.size();
    };
    for (auto id : order.nodes) {
        std::vector<States> islandStates;
    if (schedule.stateCut) {
            persistent.selectOwner(schedule.stateCut->hierarchical ? schedule.stateCut->islandOfNode[id]
                                                                   : schedule.stateCut->lane[id]);
        }
        const auto& node = schedule.nodes[id];
        if (node.decodeFamily) {
            storeDecodeFamily(*node.decodeFamily);
            continue;
        }
        for (const auto family : node.decodeFamilies) storeDecodeFamily(family);
        for (const auto op : node.members) {
            const auto kind = graph.opKind(op);
            const bool held = kind == sim::op::dpicCall ||
                (kind == sim::op::systemFunction && grh::systemFunctionEffect(graph, op) == "sample");
            for (const auto value : graph.opResults(op)) {
                if (stringLiterals.contains(value) || (!held && !boundaries.contains(value)))
                    continue;
                auto [entry, inserted] = computeNames.try_emplace(value);
                if (!inserted) continue;
                const auto type = storageType(graph, value, &elements);
                entry->second = persistent.add(privateType(type));
                // Address-taking consumers still need a stable cell. Internal
                // constants have no observable transition on the initial scan.
                if (!eventTwoLayer || held || dynamicCounts || sampleState || !type.shape.empty() ||
                    type.kind != ValueType::Logic || type.domain != LogicDomain::TwoState ||
                    type.width > 64 || elements.contains(value) || publications.contains(value)) continue;
                const auto& boundary = schedule.boundaries[boundaries.at(value)];
                if (boundary.event || boundary.output || boundary.nba || boundary.producer != id) continue;
                if (const auto bits = simplify::logicConstant(graph, value)) {
                    initializedConstants.insert(value);
                    constantInitializers.push_back({op, assignment(entry->second, hexWord(bits->getRawPtr()[0])), {}, value});
                }
            }
        }
    }
    ValueSet gateResults;
    for (const auto detector : eventDetectors)
        gateResults.insert(graph.opResults(detector).front());
    for (const auto& node : schedule.nodes) {
        if (eventTwoLayer) {
            // Calls can use their actual trigger even if a different detector
            // represents it in the schedule's canonical event set.
            for (const auto operation : node.members)
                if (isCall(graph.opKind(operation)) &&
                    readAttribute<bool>(graph, operation, "eventDriven").value_or(false))
                    gateResults.insert(graph.opOperands(operation).front());
        } else {
            for (const auto detector : node.gate)
                gateResults.insert(graph.opResults(detector).front());
        }
    }
    for (const auto& state : schedule.states)
        for (const auto op : state.nba) {
            const auto operands = graph.opOperands(op);
            gateResults.insert(operands.begin(), operands.end());
        }
    ValueSet outputReads;
    for (const auto& port : outputs) outputReads.insert(port.value);
    for (const auto operation : graph.operations()) {
        if (partition::isDelayedDisplay(graph, operation)) {
            const auto args = graph.opOperands(operation).subspan(2);
            outputReads.insert(args.begin(), args.end());
        }
    }
    if (schedule.cones.activityDrivenOutputs) gateResults.insert(outputReads.begin(), outputReads.end());
    ValueSet outputImports;
    if (eventTwoLayer) {
        const std::unordered_set<OperationId, OperationIdHash> definitions(
            schedule.cones.output.begin(), schedule.cones.output.end());
        const auto import = [&](ValueId value) {
            if (!definitions.contains(graph.valueDef(value))) outputImports.insert(value);
        };
        for (const auto value : outputReads) import(value);
        for (const auto op : schedule.cones.output)
            for (const auto operand : graph.opOperands(op))
                import(operand);
        gateResults.insert(outputImports.begin(), outputImports.end());
    }
    if (schedule.stateCut) persistent.selectOwner(noNode);
    addConeFields(persistent, graph, eventOps, gateResults, boundaries,
                  maxFunctionOps, eventNames, elements, stringLiterals, scopes.ids);
    if (eventTwoLayer) {
        shape.eventDetectorSlots.reserve(eventDetectors.size());
        for (const auto detector : schedule.cones.event) {
            if (eventDetectors.contains(detector))
                shape.eventDetectorSlots.emplace_back(detector, eventNames.at(graph.opResults(detector).front()));
        }
        if (shape.eventDetectorSlots.size() != eventDetectors.size())
            throw std::invalid_argument("sn_event detector has no persistent Event slot");
        if (!sampleState && !dynamicCounts)
            shape.primaryClock = planPrimaryClock(graph, schedule, shape, inputMembers, computeNames, eventNames);
    }
    addConeFields(persistent, graph, schedule.cones.output, outputReads, {},
                  maxFunctionOps, outputNames, elements, stringLiterals);
    persistent.declare(shape);
    // declare() clears each pool on every init(). Compute omits these writes.
    shape.initialize.insert(shape.initialize.end(), std::make_move_iterator(constantInitializers.begin()),
                            std::make_move_iterator(constantInitializers.end()));
    if (!schedule.decodeFamilies.empty())
        addDecoderSelection(shape, schedule.decodeFamilies.size());
    for (const auto& [id, name] : eventNames) computeNames.try_emplace(id, name);
    ValueNames outputSources;
    if (eventTwoLayer) {
        shape.boundarySlots.reserve(shape.boundaryValues.size());
        for (const auto value : shape.boundaryValues)
            shape.boundarySlots.push_back(stringLiterals.contains(value) ? std::string{} : computeNames.at(value));
        for (const auto value : outputImports) {
            if (const auto source = computeNames.find(value); source != computeNames.end())
                outputSources.emplace(value, source->second);
        }
        ValueSet outputValues = outputImports;
        for (const auto op : schedule.cones.output)
            for (const auto value : graph.opResults(op))
                outputValues.insert(value);
        shape.outputValueSlots.reserve(outputValues.size());
        for (const auto value : outputValues) {
            if (stringLiterals.contains(value)) continue;
            if (const auto source = outputSources.find(value); source != outputSources.end())
                shape.outputValueSlots.emplace_back(value, source->second);
            else if (const auto destination = outputNames.find(value); destination != outputNames.end())
                shape.outputValueSlots.emplace_back(value, destination->second);
            else
                shape.outputValueSlots.emplace_back(value, "grh_o_" + number(value.index));
        }
        std::ranges::sort(shape.outputValueSlots, {}, [](const auto& entry) { return entry.first.index; });
    }
    const auto& outputFallback = eventTwoLayer ? outputSources : computeNames;
    if (sampleState) planSamples(shape, graph, states, computeNames, eventNames, outputNames, elements);
    // Only actual Event-only values use Event storage from within Compute.
    // Shared Event and Compute operations own two independently sampled values.
    const auto event = Lowering(graph, Phase::Event, eventNames, computeNames, states, boundaries, shape.activity,
                                partition::noNode, false, nullptr, &elements)
                           .withOutputPublications(publications).withStringLiterals(stringLiterals);
    const auto output = Lowering(graph, Phase::Output, outputNames, outputFallback, states, boundaries, shape.activity,
                                 partition::noNode, false, nullptr, &elements)
                            .withOutputPublications(publications).withStringLiterals(stringLiterals);
    lowerDeferredOutputs(shape, graph, output, publications, dirtyOutputs);
    if (shape.backdoor) shape.backdoor->deferredOutputs = dirtyOutputs;
    const auto nba = Lowering(graph, Phase::Compute, computeNames, computeNames, states, boundaries,
                             shape.activity, partition::noNode, false, nullptr, &elements)
                         .withSamples(shape.sampling).withStringLiterals(stringLiterals);
    std::vector<States> islandStates;
    if (schedule.stateCut) {
        const auto& cut = *schedule.stateCut;
        auto& transfers = *(shape.activity.transfers = std::make_shared<emit::StateTransfers>());
        transfers.workers.resize(cut.transferWorkerCount());
        transfers.entries.resize(schedule.states.size());
        std::vector<std::vector<OperationId>> ports(schedule.states.size());
        for (auto id : schedule.compute) {
            for (auto op : schedule.nodes[id].members) {
                if (!isWrite(graph.opKind(op))) continue;
                const auto i = states.at(stateDeclaration(graph, op)).index;
                if (cut.exported[i]) {
                    if (cut.hierarchical &&
                        cut.commitKind[i] != CommitKind::ExportScalar &&
                        cut.commitKind[i] != CommitKind::ExportArray)
                        throw std::logic_error("Exported state missing ExportScalar/ExportArray CommitKind");
                    ports[i].push_back(op);
                }
            }
        }
        Storage logs("grh_log_");
        // Scalar slots are a dense prefix of each typed owner pool. The
        // pending pool contains only exported values. Arrays log write ports.
        auto sorted = order.states;
        std::ranges::stable_sort(sorted, {}, [&](auto i) { return cells[i]; });
        for (auto i : sorted) {
            if (ports[i].empty()) continue;
            const auto& row = schedule.states[i];
            const auto& state = states.at(row.declaration);
            if (!state.type.shape.empty()) continue;
            const auto owner = cut.transferOwner(i);
            auto& worker = transfers.workers[owner];
            auto& entry = transfers.entries[i];
            entry.index = worker.states.size();
            worker.states.push_back(i);
            const auto [pool, cell] = cells[i];
            const auto pending = "grh_pending_" + number(pool);
            if (cell == 0)
                worker.scalars.push_back({entry.index, 0, "grh_state_" + number(pool), pending});
            auto& run = worker.scalars.back();
            if (run.pending != pending || run.count++ != cell)
                throw std::logic_error("Noncontiguous pending scalar pool");
            entry.pending = pending + "[" + number(cell) + "]";
            entry.current = state.member;
            entry.single = ports[i].size() == 1;
            const bool mergedWritesAllowed =
                shape.activity.eventTwoLayer && !shape.activity.perfCounters &&
                !shape.activity.dynamicCounts && !shape.sampling;
            if (!entry.single && mergedWritesAllowed && row.writers.size() == 1) {
                const auto& box = schedule.nodes[row.writers.front()];
                entry.single = shape_detail::planMergedWrites(graph, box, shape.segmentMaxOps).contains(row.declaration);
            }
            if (!entry.single)
                for (auto op : ports[i]) transfers.logs.try_emplace(op);
        }
        for (const auto& worker : transfers.workers) {
            for (const auto& run : worker.scalars)
                shape.members.emplace_back("std::array<typename decltype(" + run.state + ")::value_type, " +
                                           number(run.count) + "> " + run.pending + "{};");
        }
        for (auto i : order.states) {
            if (ports[i].empty()) continue;
            const auto a = cut.transferOwner(i);
            auto& worker = transfers.workers[a];
            auto& entry = transfers.entries[i];
            if (entry.pending.empty()) {
                logs.selectOwner(a);
                entry.index = worker.states.size();
                worker.states.push_back(i);
                // Consecutive ports often have identical replay code. Use
                // the same typed log pools for singletons and strided runs.
                using Cell = std::pair<std::size_t, std::size_t>;
                std::vector<Cell> first;
                std::string previous;
                std::string previousBody;
                std::size_t firstEn = 0;
                std::size_t length = 0;
                const auto flush = [&] {
                    if (!length) return;
                    if (entry.commit.empty() || entry.commit.back().size() >= 16384) entry.commit.emplace_back();
                    const bool useFastDirtyScan = [&] {
                        if (length < 16 || firstEn >= first.size()) return false;
                        const auto [enPool, enCell] = first[firstEn];
                        (void)enCell;
                        if (enPool == noNode) return false;
                        return std::ranges::count(first, enPool, &Cell::first) == 1;
                    }();
                    if (useFastDirtyScan) {
                        const auto [enPool, enCell] = first[firstEn];
                        entry.commit.back() += "grh_runtime::forEachDirtyPort(&grh_log_" + number(enPool) + "[" +
                                               number(enCell) + "], " + number(length) +
                                               ", [&](std::size_t grh_port) {\n" + previousBody + "});\n";
                    } else {
                        entry.commit.back() += "for (std::size_t grh_port = 0; grh_port < " + number(length) +
                                               "; ++grh_port) {\n" + previous + "}\n";
                    }
                    length = 0;
                };
                for (auto op : ports[i]) {
                    const auto args = graph.opOperands(op);
                    auto& names = transfers.logs[op];
                    names.resize(args.size());
                    const auto en = graph.opKind(op) == sim::op::latchWritePort ? 0u : 1u;
                    std::vector<Cell> cells(args.size(), {noNode, 0});
                    for (auto k = en; k < args.size(); ++k) {
                        cells[k] = logs.allocate(k == en ? "bool" : privateType(storageType(graph, args[k], &elements)));
                        names[k] = storageCellName("grh_log_", cells[k].first, cells[k].second);
                    }
                    const auto replayParts = [&](const auto& base) {
                        auto refs = names;
                        for (auto k = en; k < cells.size(); ++k) {
                            const auto [pool, cell] = base[k];
                            const auto stride = std::ranges::count(cells, pool, &Cell::first);
                            refs[k] = "grh_log_" + number(pool) + "[" + number(cell) + " + grh_port * " +
                                      number(stride) + "]";
                        }
                        std::string body =
                            nba.write(op, false, refs, {}, true, false, {}, false, nullptr, {}, true);
                        std::string full = "if (" + refs[en] + ") {\n" + refs[en] + " = false;\n" + body + "}\n";
                        return std::pair{std::move(full), std::move(body)};
                    };
                    if (length) {
                        bool consecutive = cells.size() == first.size() && en == firstEn;
                        for (std::size_t k = 0; consecutive && k < cells.size(); ++k) {
                            const auto [pool, cell] = cells[k];
                            const auto stride = pool == noNode ? 0 : std::ranges::count(cells, pool, &Cell::first);
                            consecutive = first[k].first == pool && first[k].second + length * stride == cell;
                        }
                        if (!consecutive || previous != replayParts(first).first) flush();
                    }
                    if (!length) {
                        first = cells;
                        firstEn = en;
                        auto [full, body] = replayParts(first);
                        previous = std::move(full);
                        previousBody = std::move(body);
                    }
                    ++length;
                }
                flush();
            }
            entry.dirty = "dirty_words_" + number(a) + "[" + number(entry.index / 64) + "]";
            entry.bit = hexWord(uint64_t{1} << (entry.index % 64));
        }
        logs.declare(shape);

        // Wave 11 Pillar A (P11C-1): Per-Island L3-Local Imported State Shadows (`grh_shadow_*`).
        // Authoritatively derives remote reader islands from schedule.states[i].readers BEFORE
        // sticky/activity elision, allocates typed alignas(64) pools grouped by unique p3_pull
        // writerLane, marks one rollbackAnchor per exported state, and routes ONLY Phase::Compute
        // remote reads through grh_shadow_* (eliminating cross-CCD b1 & p2 RFO invalidations!).
        const bool wantHierShadow = cut.hierarchical && cut.islandCount > 1 && [] {
            if (const char* v = core::generationOption("hier-shadow"); v && v[0] != '\0')
                return std::string_view(v) != "0";
            return true;
        }();
        if (wantHierShadow) {
            const uint32_t C = cut.islandCount;
            const uint32_t B = cut.lanesPerIsland;
            std::vector<uint8_t> eventWritesState(schedule.states.size(), 0u);
            for (auto op : schedule.cones.event) {
                if (!isWrite(graph.opKind(op))) continue;
                const auto decl = stateDeclaration(graph, op);
                if (const auto it = states.find(decl); it != states.end())
                    eventWritesState[it->second.index] = 1u;
            }
            auto& sp = transfers.shadowPlan;
            sp.copies.clear();
            bool allShadowed = true;
            bool allAnchors = true;
            bool eventWritesShadowed = false;
            std::vector<uint64_t> laneShadowLoad(static_cast<std::size_t>(C) * B, 0u);
            const bool hasShadowGuide = guideModel && guideModel->sampleCount() > 0;

            // Exact C++ storage footprint matching privateType(st.type):
            // arrays store each element in uintType(leafWidth()) (e.g. 1-bit arrays use uint8_t = 1 B/elem!).
            auto storageBytesOf = [](const LogicalType& type) -> uint64_t {
                if (type.kind == ValueType::Real) return 8u;
                if (type.kind == ValueType::String) return 32u;
                auto uintBytes = [](int64_t w) -> uint64_t {
                    if (w <= 8) return 1u;
                    if (w <= 16) return 2u;
                    if (w <= 32) return 4u;
                    if (w <= 64) return 8u;
                    return static_cast<uint64_t>((w + 63) / 64) * 8u;
                };
                if (!type.shape.empty()) {
                    const int64_t lw = std::max<int64_t>(1, type.leafWidth());
                    const uint64_t elems = static_cast<uint64_t>(std::max<int64_t>(1, type.width / lw));
                    return elems * uintBytes(lw);
                }
                return uintBytes(type.width);
            };

            struct PendingShadowCopy {
                uint64_t hotWeight;
                uint32_t trueBytes;
                std::size_t state;
                uint32_t srcLane;
                uint32_t srcBit;
                uint32_t dstIsland;
                uint32_t srcPool;
                uint32_t srcCell;
                bool isArray;
                bool rollbackAnchor;
            };
            std::vector<PendingShadowCopy> pendingCopies;

            for (std::size_t i = 0; i < schedule.states.size(); ++i) {
                if (!cut.exported[i]) continue;
                const auto& row = schedule.states[i];
                const uint32_t ownerIsl = cut.owner[i];
                const auto& st = states.at(row.declaration);
                const bool hasTransfer = transfers.entries[i].index != partition::noNode;
                const bool triviallyCopyable = (st.type.kind != ValueType::String);

                // Collect authoritative remote reader islands directly from schedule.states[i].readers.
                uint64_t remMask = 0;
                for (auto node : row.readers) {
                    if (node < cut.islandOfNode.size()) {
                        const uint32_t rIsl = cut.islandOfNode[node];
                        if (rIsl < C && rIsl != ownerIsl) remMask |= (uint64_t{1} << rIsl);
                    }
                }
                if (!hasTransfer || !triviallyCopyable) {
                    if (remMask != 0) allShadowed = false;
                    if (!ports[i].empty()) allAnchors = false;
                    continue;
                }
                if (remMask == 0) {
                    if (!ports[i].empty()) allAnchors = false;
                    continue;
                }
                const uint64_t rawBytes = storageBytesOf(st.type);
                // ShadowCopyDesc::bytesAndFlags encodes byte length in the low 31 bits (bit 31 is kAnchorBit).
                // Exclude zero-sized or >= 2 GiB states from the shadow plan so their byte count never truncates.
                constexpr uint64_t kMaxShadowCopyBytes = 0x7fffffffULL;
                if (rawBytes == 0 || rawBytes > kMaxShadowCopyBytes) {
                    allShadowed = false;
                    if (!ports[i].empty()) allAnchors = false;
                    continue;
                }
                const uint32_t trueBytes = static_cast<uint32_t>(rawBytes);
                const double tr = hasShadowGuide ? guideModel->stateToggleRatePerCycle(row.declaration) : 0.05;
                // Cycle-equivalent pull weight: dynamic memcpy + descriptor cost + static footprint/scan floor.
                const double physW = tr * (12.0 + double(trueBytes) / 16.0) + 1.5 + double(trueBytes) / 1024.0;
                const uint64_t hotW = std::max<uint64_t>(1u, static_cast<uint64_t>(std::llround(physW * 256.0)));
                const uint32_t srcLane = cut.transferOwner(i);
                const uint32_t srcBit = static_cast<uint32_t>(transfers.entries[i].index);
                const auto [srcPool, srcCell] = cells[i];
                const bool isArr = !st.type.shape.empty();
                bool firstAnchor = true;

                for (uint64_t bits = remMask; bits; bits &= bits - 1) {
                    const uint32_t dst = static_cast<uint32_t>(std::countr_zero(bits));
                    pendingCopies.push_back({
                        hotW, trueBytes, i, srcLane, srcBit, dst,
                        static_cast<uint32_t>(srcPool), static_cast<uint32_t>(srcCell),
                        isArr, firstAnchor
                    });
                    firstAnchor = false;
                }
                if (eventWritesState[i]) eventWritesShadowed = true;
            }

            // Sender-coalesced LPT assignment across each dst island's B lanes:
            // - Wide arrays (>= 512 B) are placed individually via LPT so hot multi-KB arrays never collide on 1 lane.
            // - Small copies (< 512 B) are grouped by (dstIsland, sourceLane) when their sender weight fits
            //   <= islandSmallWeight / (2*B) (slashing c_pages/c_words & remote exported_changed_ loads by ~6-8x!),
            //   or subdivided by (dstIsland, sourceLane, srcBit/64) for super-heavy senders (still ~4-6x fewer c_words!).
            std::vector<uint64_t> islSmallW(C, 0u);
            std::map<std::pair<uint32_t, uint32_t>, std::vector<std::size_t>> byDstSrc;
            std::vector<std::size_t> wideIndices;
            for (std::size_t idx = 0; idx < pendingCopies.size(); ++idx) {
                const auto& pc = pendingCopies[idx];
                if (pc.trueBytes >= 512u) {
                    wideIndices.push_back(idx);
                } else {
                    islSmallW[pc.dstIsland] += pc.hotWeight;
                    byDstSrc[{pc.dstIsland, pc.srcLane}].push_back(idx);
                }
            }

            struct ShadowBucket {
                uint64_t hotWeight;
                uint32_t maxBytes;
                uint32_t dstIsland;
                std::size_t firstState;
                std::vector<std::size_t> members;
            };
            std::vector<ShadowBucket> buckets;
            buckets.reserve(wideIndices.size() + byDstSrc.size() * 2);
            for (std::size_t idx : wideIndices) {
                const auto& pc = pendingCopies[idx];
                buckets.push_back({pc.hotWeight, pc.trueBytes, pc.dstIsland, pc.state, {idx}});
            }
            for (auto& [key, idxs] : byDstSrc) {
                const uint32_t dst = key.first;
                uint64_t grpW = 0;
                uint32_t maxB = 0;
                std::size_t minSt = SIZE_MAX;
                for (std::size_t idx : idxs) {
                    grpW += pendingCopies[idx].hotWeight;
                    maxB = std::max(maxB, pendingCopies[idx].trueBytes);
                    minSt = std::min(minSt, pendingCopies[idx].state);
                }
                const uint64_t senderCap = std::max<uint64_t>(1u, islSmallW[dst] / std::max<uint32_t>(1u, 2u * B));
                if (grpW <= senderCap) {
                    buckets.push_back({grpW, maxB, dst, minSt, std::move(idxs)});
                } else {
                    // Subdivide heavy sender lane by 64-bit dirty word (srcBit / 64) so each dirty word
                    // stays on ONE receiver lane while preserving tight 8-lane balance.
                    std::map<uint32_t, std::vector<std::size_t>> byWord;
                    for (std::size_t idx : idxs)
                        byWord[pendingCopies[idx].srcBit / 64u].push_back(idx);
                    for (auto& [wIdx, wIdxs] : byWord) {
                        (void)wIdx;
                        uint64_t ww = 0;
                        uint32_t wMaxB = 0;
                        std::size_t wMinSt = SIZE_MAX;
                        for (std::size_t idx : wIdxs) {
                            ww += pendingCopies[idx].hotWeight;
                            wMaxB = std::max(wMaxB, pendingCopies[idx].trueBytes);
                            wMinSt = std::min(wMinSt, pendingCopies[idx].state);
                        }
                        buckets.push_back({ww, wMaxB, dst, wMinSt, std::move(wIdxs)});
                    }
                }
            }

            std::ranges::stable_sort(buckets, [](const ShadowBucket& a, const ShadowBucket& b) {
                if (a.hotWeight != b.hotWeight) return a.hotWeight > b.hotWeight;
                if (a.maxBytes != b.maxBytes) return a.maxBytes > b.maxBytes;
                if (a.dstIsland != b.dstIsland) return a.dstIsland < b.dstIsland;
                return a.firstState < b.firstState;
            });

            sp.copies.reserve(pendingCopies.size());
            for (const auto& bkt : buckets) {
                uint32_t bestLocal = 0;
                uint64_t bestLoad = UINT64_MAX;
                const std::size_t baseLane = static_cast<std::size_t>(bkt.dstIsland) * B;
                // Leave the caller free to dispatch the next round once all
                // commits are visible. Keep every copy on its receiver island.
                const bool reserveCaller = baseLane == 0 && B >= 4 && schedule.mtasks && schedule.mtasks->freezeSchedule;
                for (uint32_t l = reserveCaller ? 1U : 0U; l < B; ++l) {
                    if (laneShadowLoad[baseLane + l] < bestLoad) {
                        bestLoad = laneShadowLoad[baseLane + l];
                        bestLocal = l;
                    }
                }
                const uint32_t wLane = static_cast<uint32_t>(baseLane + bestLocal);
                laneShadowLoad[wLane] += bkt.hotWeight;

                for (std::size_t idx : bkt.members) {
                    const auto& pc = pendingCopies[idx];
                    emit::StateTransfers::ShadowCopy sc{};
                    sc.state = pc.state;
                    sc.sourceLane = pc.srcLane;
                    sc.sourceBit = pc.srcBit;
                    sc.dstIsland = pc.dstIsland;
                    sc.writerLane = wLane;
                    sc.srcPool = pc.srcPool;
                    sc.srcCell = pc.srcCell;
                    sc.bytes = pc.trueBytes;
                    sc.isArray = pc.isArray;
                    sc.rollbackAnchor = pc.rollbackAnchor;
                    sp.copies.push_back(sc);
                }
            }

            // Sort by (writerLane, sourceLane, sourceBit) BEFORE typed Storage allocation so every
            // (writerLane, type) gets ONE contiguous alignas(64) std::array<T, N> (0 false sharing!).
            std::ranges::sort(sp.copies, {}, [](const auto& c) {
                return std::tuple{c.writerLane, c.sourceLane, c.sourceBit, c.dstIsland, c.state};
            });

            Storage shadows("grh_shadow_");
            islandStates.assign(C, states);
            uint64_t totalShadowBytes = 0;
            for (auto& copy : sp.copies) {
                const auto decl = schedule.states[copy.state].declaration;
                const auto& st = states.at(decl);
                const auto storageTypeName = privateType(st.type);
                const bool fillElems = !st.type.shape.empty() && !smallLeafArray(st.type);
                shadows.selectOwner(copy.writerLane);
                const auto [poolId, cellId] = shadows.allocate(storageTypeName, fillElems, /*forceAlign64=*/true);
                copy.shadowPool = static_cast<uint32_t>(poolId);
                copy.shadowCell = static_cast<uint32_t>(cellId);
                islandStates[copy.dstIsland].at(decl).member = storageCellName("grh_shadow_", poolId, cellId);
                totalShadowBytes += copy.bytes;
            }
            shadows.declare(shape);
            sp.allRemoteReadsShadowed = allShadowed;
            sp.allExportsHaveAnchor = allAnchors;
            sp.eventWritesShadowed = eventWritesShadowed;

            if (core::generationFlag("mtask-debug")) {
                std::fprintf(stderr,
                             "[shape-dbg-hier-shadow] copies=%zu pools=%zu bytes=%llu allShadowed=%d allAnchors=%d eventWrites=%d\n",
                             sp.copies.size(), shadows.poolCount(),
                             static_cast<unsigned long long>(totalShadowBytes),
                             sp.allRemoteReadsShadowed ? 1 : 0,
                             sp.allExportsHaveAnchor ? 1 : 0,
                             sp.eventWritesShadowed ? 1 : 0);
            }
        }
    }
    partition::LocalValues persistentValues;
    for (const auto& [value, name] : computeNames)
        persistentValues.emplace(value);

    const auto lower = [&](const Lowering& scope, OperationId op, Phase phase, bool peeled = false,
                           const partition::LocalMember* local = nullptr) {
        try {
            return makeOperation(design, graph, scope, output, op, phase, peeled, local);
        } catch (const std::exception& error) {
            throw std::invalid_argument(graph.operationDisplayName(op) + " [" +
                std::string(toString(graph.opKind(op))) + "]: " + error.what());
        }
    };
    const auto lowerWrites = [&](const Lowering& scope, std::span<const OperationId> operations,
                                 ShapeBatch& batch, bool peeled, const partition::GuardedWrites& guards,
                                 const partition::LocalNode* local = nullptr, ValueNames* loads = nullptr,
                                 ValueNames* conditions = nullptr, std::size_t* omitted = nullptr,
                                 SegmentLocals* slots = nullptr, std::vector<std::size_t>* ends = nullptr,
                                 NodeDecoders* decoders = nullptr,
                                 const shape_detail::MergedWrites& merged = {}, bool sticky = false) {
        const auto emitCache = [&](const Lowering& reader, const partition::LocalCache& cache, bool predicate,
                                   ValueNames& names) {
            auto name = std::string(predicate ? "grh_condition_" : "grh_load_") + number(cache.value.index);
            // Multi-cluster boxes can cache the same value in several effect
            // regions. Each cache has its own declaration and lifetime.
            if (eventTwoLayer && schedule.capacity > 1)
                name += "_" + number(cache.member);
            const auto expression = predicate ? condition(reader.value(cache.value)) : reader.storage(cache.value);
            const bool scoped = slots && (cache.guard == partition::noNode ||
                std::ranges::any_of(guards.runs, [&](const auto& run) { return run.begin == cache.guard; }));
            if (scoped) {
                // A guarded cache and an outer cache of the same value may
                // both be live in a segment.
                if (cache.guard != partition::noNode) name += "_" + number(cache.guard);
                const auto type = predicate ? "bool" : privateType(storageType(graph, cache.value, &elements));
                name = slots->add(type, std::move(name));
            }
            const auto code = cacheAssignment(name, expression, predicate, scoped);
            names.insert_or_assign(cache.value, std::move(name));
            return code;
        };
        const auto outerCache = [&](const partition::LocalCache& cache, bool predicate, ValueNames& names) {
            Statement statement{{}, emitCache(scope, cache, predicate, names)};
            statement.provenanceOperations = cache.consumers;
            batch.statements.push_back(std::move(statement));
        };
        std::unordered_multimap<std::size_t, const partition::LocalCache*> guardedLoads, guardedConditions;
        std::vector<const partition::LocalCache*> outerLoads, outerConditions;
        const auto rewrites = local ? std::span<const partition::LocalMember>(local->members) : std::span<const partition::LocalMember>{};
        const auto direct = [&](std::size_t index) {
            return local && rewrites[index].directArrayWrite;
        };
        const auto rewriteRange = [&](std::size_t begin, std::size_t count) {
            return local ? rewrites.subspan(begin, count) : rewrites;
        };
        if (local) {
            const auto split = [&](const std::vector<partition::LocalCache>& caches, auto& outer, auto& inner) {
                for (const auto& cache : caches) {
                    if (stringLiterals.contains(cache.value)) continue;
                    if (cache.guard == partition::noNode) outer.push_back(&cache);
                    else inner.emplace(cache.member, &cache);
                }
            };
            split(local->loads, outerLoads, guardedLoads);
            split(local->conditions, outerConditions, guardedConditions);
        }
        const auto emitGuardCaches = [&](const Lowering& reader, std::size_t member,
                                         ValueNames& privateLoads, ValueNames& privateConditions) {
            std::string code;
            const auto [loadBegin, loadEnd] = guardedLoads.equal_range(member);
            for (auto it = loadBegin; it != loadEnd; ++it)
                code += emitCache(reader, *it->second, false, privateLoads);
            const auto [conditionBegin, conditionEnd] = guardedConditions.equal_range(member);
            for (auto it = conditionBegin; it != conditionEnd; ++it)
                code += emitCache(reader, *it->second, true, privateConditions);
            return code;
        };
        const auto emitProducer = [&](const Lowering& reader, std::size_t member, bool assembly,
                                      bool declare = true) {
            const auto* rewrite = local ? &local->members[member] : nullptr;
            if (rewrite && rewrite->omit) return std::string{};
            const auto producer = operations[member];
            const auto result = graph.opResults(producer).front();
            if (stringLiterals.contains(result)) return std::string{};
            const auto name = reader.storage(result);
            if (assembly && (!rewrite || (!rewrite->replacement && rewrite->expression < 0))) {
                if (auto construction = reader.assembly(producer, name))
                    return declareAssembly(*construction, name);
            }
            auto code = declare ? declareLocal(privateType(storageType(graph, result, &elements)), name)
                                : std::string{};
            auto lowered = lower(reader, producer, Phase::Compute, false, rewrite);
            for (const auto& statement : lowered.statements) code += statement.code;
            return code;
        };
        ValueNames privateLoads, privateConditions;
        auto inside = scope.withCaches(privateLoads, privateConditions);
        std::size_t extraStatements = 0;
        const auto tail = slots ? WriteTail{} : planWriteTail(graph, operations, merged);
        const auto writePredicate = [&](ValueId enable) {
            if (sticky && boundaries.contains(enable)) return condition(computeNames.at(enable));
            return scope.predicate(enable);
        };
        const bool provenance = core::detail::firrtlProvenanceEnabled();
        const auto canFlushInside = [&](std::size_t begin) {
            return !slots && eventTwoLayer && !peeled && !decoders && !shape.sampling && !dynamicCounts &&
                !shape.activity.perfCounters && !provenance &&
                privateWriteInputs(graph, operations.first(begin), persistentValues);
        };
        const auto closeWriteGuard = [&](bool flush) {
            batch.statements.push_back({{}, std::string(closeGuard)});
            if (flush) batch.privateWrites.flushBeforeClose = batch.statements.size() - 1;
            ++extraStatements;
        };
        const bool privateWrites = tail.begin != partition::noNode && local && canFlushInside(tail.begin);
        bool rangeGuarded = false;
        if (privateWrites) {
            const auto cell = [&](ValueId v) -> const auto& { return computeNames.at(v); };
            const auto range = writeRangeGuard(graph, persistentValues, cell, tail, batch.privateWrites);
            if (!sticky && !range.empty()) {
                batch.statements.push_back({{}, openGuard(range)});
                ++extraStatements;
                rangeGuarded = true;
            } else {
                batch.privateWrites.controls = writeControls(graph, boundaries, shape, tail);
            }
        }
        // Candidates can span guards. Keep initialization and final commit
        // outside conditional segment calls.
        std::unordered_map<OperationId, std::string, OperationIdHash> candidates;
        std::vector<OperationId> commits;
        const auto prepareWrites = [&](std::size_t begin, std::size_t end) {
            for (auto i = begin; i < end; ++i) {
                const auto state = stateDeclaration(graph, operations[i]);
                const auto it = merged.find(state);
                if (it == merged.end()) continue;
                if (i == it->second.first) {
                    const auto& layout = states.at(state);
                    auto name = "grh_next_" + number(layout.index);
                    const auto type = privateType(layout.type);
                    if (slots) name = slots->add(type, std::move(name));
                    batch.statements.push_back({{}, (slots ? "" : type + " ") + assignment(name, layout.member)});
                    candidates.emplace(state, std::move(name));
                    ++extraStatements;
                }
                if (i == it->second.last) commits.push_back(operations[i]);
                else ++batch.mergedPorts;
            }
        };
        const auto finishWrites = [&] {
            for (const auto write : commits) {
                const auto state = stateDeclaration(graph, write);
                batch.statements.push_back(scope.commitWrite(write, candidates.at(state)));
                ++extraStatements;
            }
            commits.clear();
        };
        std::size_t loadIndex = 0, conditionIndex = 0, runIndex = 0, sharedIndex = 0;
        const auto producersOf = [&](OperationId op) -> std::span<const std::size_t> {
            const auto found = guards.producers.find(op);
            if (found == guards.producers.end()) return {};
            return found->second;
        };
        const auto prepareSingle = [&](std::size_t member, std::span<const std::size_t> producers) {
            privateLoads = loads ? *loads : ValueNames{};
            privateConditions = conditions ? *conditions : ValueNames{};
            std::string preparation;
            for (const auto producer : producers) {
                preparation += emitGuardCaches(inside, producer, privateLoads, privateConditions);
                preparation += emitProducer(inside, producer, true);
            }
            return preparation + emitGuardCaches(inside, member, privateLoads, privateConditions);
        };
        const auto barrier = [&](std::size_t member) {
            return (runIndex < guards.runs.size() && guards.runs[runIndex].begin <= member) ||
                   (sharedIndex < guards.shared.size() && guards.shared[sharedIndex].firstTarget <= member) ||
                   (loadIndex < outerLoads.size() && outerLoads[loadIndex]->member <= member) ||
                   (conditionIndex < outerConditions.size() && outerConditions[conditionIndex]->member <= member);
        };
        const auto sameCell = [&](std::size_t a, std::size_t b) {
            if (b >= operations.size() || barrier(b) || (local && rewrites[b].omit) ||
                !arrayWrite(graph, states, operations[b])) return false;
            const auto state = stateDeclaration(graph, operations[a]);
            if (state != stateDeclaration(graph, operations[b])) return false;
            const auto& type = states.at(state).type;
            const auto offset = constantCell(graph, operations[a], type);
            return offset && offset == constantCell(graph, operations[b], type);
        };
        const bool chainCells = eventTwoLayer && !peeled && !shape.sampling && !dynamicCounts &&
                                !shape.activity.perfCounters && segmentMaxOps >= 2;
        // A skipped shared preparation has a defined zero value. Keep dynamic
        // state addresses guarded even when their bit width proves a bound.
        const auto dynamicRead = [&](std::span<const std::size_t> producers) {
            return std::ranges::any_of(producers, [&](auto member) {
                const auto op = operations[member];
                return isRead(graph.opKind(op)) && std::ranges::any_of(graph.opOperands(op), [&](auto value) {
                    return !transform::detail::boundedConstantIndex(graph, value);
                });
            });
        };
        std::unordered_set<std::size_t> guardedFrameInputs;
        if (slots) {
            for (const auto& block : guards.shared) {
                for (const auto target : block.targets) {
                    if (dynamicRead(producersOf(operations[target]))) guardedFrameInputs.insert(target);
                }
            }
            for (const auto& run : guards.runs)
                if (dynamicRead(run.producers)) guardedFrameInputs.insert(run.begin);
        }
        const auto startsChain = [&](std::size_t member) {
            return chainCells && arrayWrite(graph, states, operations[member]) && sameCell(member, member + 1);
        };
        // Probe only adjacent constant cells. The final store encodes the publication
        // flag or the entire direct notification, including any frame references.
        const auto chainEnd = [&](std::size_t begin) {
            const auto state = stateDeclaration(graph, operations[begin]);
            const auto limit = begin + std::min({operations.size() - begin, segmentMaxOps, std::size_t{8}});
            CellStep chain;
            std::size_t end = begin, guardedValues = 0;
            for (; end < limit && (end == begin || sameCell(begin, end)); ++end) {
                const auto op = operations[end];
                const auto producers = producersOf(op);
                if (guardedFrameInputs.contains(end) ||
                    !canUnbranchProducers(graph, operations, producers, end == begin ? OperationId{} : state))
                    break;
                CellStep step;
                const auto preparation = prepareSingle(end, producers);
                scope.guardedWrite(op, preparation, direct(end), true, &step);
                if (step.update.empty()) break;
                if (end == begin) {
                    chain = std::move(step);
                } else {
                    if (step.cell != chain.cell || step.store != chain.store ||
                        chain.cell.size() + chain.store.size() + chain.update.size() + step.update.size() + 32 >
                            segmentSourceBudget) break;
                    chain.update += step.update;
                }
                guardedValues += producers.size();
            }
            if (end - begin < 2) return begin;
            Statement statement{operations[begin], "{\n" + chain.cell + "auto grh_cur = cell;\n" +
                                chain.update + chain.store + "}\n",
                                {operations.begin() + begin + 1, operations.begin() + end}};
            if (local) {
                for (const auto op : operations.subspan(begin, end - begin)) {
                    const auto it = local->provenanceAliases.find(op);
                    if (it != local->provenanceAliases.end())
                        statement.provenanceOperations.insert(statement.provenanceOperations.end(),
                                                              it->second.begin(), it->second.end());
                }
            }
            batch.statements.push_back(std::move(statement));
            batch.guardedValues += guardedValues;
            return end;
        };
        const auto canSelectRun = [&](const WriteGroupRun& run) {
            if (!eventTwoLayer || peeled || shape.sampling || dynamicCounts || shape.activity.perfCounters ||
                run.end - run.begin < 2 || run.end - run.begin > 4 ||
                guardedFrameInputs.contains(run.begin) ||
                !canUnbranchProducers(graph, operations, run.producers)) return false;
            for (auto m = run.begin; m < run.end; ++m) {
                const auto write = operations[m];
                if ((local && rewrites[m].omit) || guardedLoads.contains(m) || guardedConditions.contains(m) ||
                    (decoders && decoders->familyByOperation.contains(write)) ||
                    !scope.canSelectWrite(write, merged.contains(stateDeclaration(graph, write)))) return false;
            }
            return true;
        };
        const auto immediate = [&](OperationId task) {
            return !shape.sampling && !peeled && immediateTask(graph, task);
        };
        bool selectRun = false;
        std::string runEnabled;
        const auto endSegment = [&] {
            const auto size = batch.statements.size();
            if (size != 0 && (ends->empty() || ends->back() != size))
                ends->push_back(size);
        };
        for (std::size_t i = 0; i < operations.size();) {
            const auto begin = i++;
            const auto op = operations[begin];
            if (begin == tail.begin) {
                std::string predicate;
                for (const auto enable : tail.enables) {
                    if (!predicate.empty()) predicate += " | ";
                    predicate += writePredicate(enable);
                }
                batch.statements.push_back({{}, openGuard(predicate)});
                ++extraStatements;
            }
            // Event segments are cut on complete emitted statements after lowering.
            if (slots && !eventTwoLayer && begin != 0 && begin % segmentMaxOps == 0) endSegment();
            const auto chunkEnd = slots && !eventTwoLayer ? begin + std::min(segmentMaxOps - begin % segmentMaxOps,
                                                              operations.size() - begin) : operations.size();
            if (local) {
                if (local->members[begin].omit) {
                    ++*omitted;
                    continue;
                }
                while (loadIndex < outerLoads.size() && outerLoads[loadIndex]->member == begin) {
                    outerCache(*outerLoads[loadIndex++], false, *loads);
                    ++extraStatements;
                }
                while (conditionIndex < outerConditions.size() && outerConditions[conditionIndex]->member == begin) {
                    outerCache(*outerConditions[conditionIndex++], true, *conditions);
                    ++extraStatements;
                }
            }
            if (decoders) {
                const auto found = decoders->familyByOperation.find(op);
                if (found != decoders->familyByOperation.end()) {
                    auto& lookup = decoders->statements[found->second];
                    if (lookup.operation == op) {
                        const bool isolate = slots && !eventTwoLayer && lookup.additionalOperations.size() + 1 > chunkEnd - begin;
                        if (isolate) endSegment();
                        batch.statements.push_back(std::move(lookup));
                        if (isolate) endSegment();
                    }
                    continue;
                }
            }
            while (sharedIndex < guards.shared.size() && guards.shared[sharedIndex].firstTarget == begin) {
                const auto& block = guards.shared[sharedIndex++];
                privateLoads = loads ? *loads : ValueNames{};
                privateConditions = conditions ? *conditions : ValueNames{};
                std::string predicate, body;
                for (const auto enable : block.enables) {
                    if (!predicate.empty()) predicate += " || ";
                    predicate += scope.predicate(enable);
                }
                for (const auto producer : block.producers) {
                    body += emitGuardCaches(inside, producer, privateLoads, privateConditions);
                    body += emitProducer(inside, producer, false, false);
                }
                if (!body.empty()) {
                    batch.statements.push_back({{}, guarded(predicate, body)});
                    ++extraStatements;
                }
                batch.guardedValues += block.producers.size();
            }
            const bool grouped = runIndex < guards.runs.size() && guards.runs[runIndex].begin <= begin;
            const std::string* candidate = nullptr;
            if (!merged.empty() && isWrite(graph.opKind(op))) {
                if (!grouped) prepareWrites(begin, i);
                else if (guards.runs[runIndex].begin == begin) prepareWrites(begin, guards.runs[runIndex].end);
                const auto found = candidates.find(stateDeclaration(graph, op));
                if (found != candidates.end()) candidate = &found->second;
            }
            if (grouped) {
                const auto& run = guards.runs[runIndex];
                const auto first = batch.statements.size();
                std::string preparation;
                if (run.begin == begin) {
                    privateLoads = loads ? *loads : ValueNames{};
                    privateConditions = conditions ? *conditions : ValueNames{};
                    selectRun = canSelectRun(run);
                    runEnabled = "grh_write_enabled_" + number(begin);
                    if (slots) {
                        runEnabled = slots->add("bool", std::move(runEnabled));
                        batch.statements.push_back({{}, assignment(runEnabled, scope.predicate(run.enable))});
                        if (selectRun) ++extraStatements;
                        if (eventTwoLayer && run.producers.size() + (run.end - run.begin) >= 16) endSegment();
                        const auto firstProducer = batch.statements.size();
                        std::size_t count = 0;
                        for (const auto producer : run.producers) {
                            auto code = emitGuardCaches(inside, producer, privateLoads, privateConditions);
                            code += emitProducer(inside, producer, false, false);
                            if (!code.empty()) {
                                if (selectRun) ++extraStatements;
                                else code = guarded(runEnabled, code);
                                batch.statements.push_back({{}, std::move(code)});
                            }
                            if (!eventTwoLayer && ++count % segmentMaxOps == 0) endSegment();
                        }
                        if (eventTwoLayer && !selectRun)
                            slots->recordWriteGuard(firstProducer, batch.statements.size(), runEnabled);
                    } else {
                        preparation = selectRun ? "const bool " + assignment(runEnabled, scope.predicate(run.enable))
                                                : openGuard(writePredicate(run.enable));
                        for (const auto producer : run.producers) {
                            preparation += emitGuardCaches(inside, producer, privateLoads, privateConditions);
                            preparation += emitProducer(inside, producer, selectRun);
                        }
                    }
                    batch.guardedValues += run.producers.size();
                    batch.groupedWrites += run.end - run.begin;
                    batch.writeGroupIds.push_back(run.id);
                }
                if (selectRun) {
                    // The first store may overwrite an input of the shared predicate.
                    auto code = inside.write(op, false, {}, {}, false, direct(begin),
                                             candidate ? *candidate : std::string{}, true, nullptr, runEnabled);
                    batch.statements.push_back({op, preparation + code});
                    if (i == run.end) {
                        finishWrites();
                        ++runIndex;
                    }
                    continue;
                }
                preparation += emitGuardCaches(inside, begin, privateLoads, privateConditions);
                const auto firstWrite = batch.statements.size();
                if (operations.size() > maxFunctionOps && arrayWrite(graph, states, op)) {
                    while (i < std::min(run.end, chunkEnd) && arrayWrite(graph, states, operations[i]) &&
                           !guardedLoads.contains(i) && !guardedConditions.contains(i)) ++i;
                    auto statements = arrayWrites(graph, inside, operations.subspan(begin, i - begin),
                                                        false, maxFunctionOps, true, rewriteRange(begin, i - begin),
                                                        eventTwoLayer);
                    // Keep each generated write statement a complete scope so
                    // source-size cuts can also land inside a shared run.
                    for (auto& statement : statements) batch.statements.push_back(std::move(statement));
                } else if (candidate) {
                    batch.statements.push_back({op, inside.write(op, false, {}, {}, true, false, *candidate)});
                } else {
                    batch.statements.push_back(inside.groupWrite(op, direct(begin)));
                }
                if (slots) {
                    // The enable is sampled once even if writes mutate the
                    // storage from which it was computed.
                    if (eventTwoLayer) {
                        batch.statements[firstWrite].code.insert(0, preparation);
                        for (auto j = firstWrite; j < batch.statements.size(); ++j)
                            batch.statements[j].code = guarded(runEnabled, batch.statements[j].code);
                        slots->recordWriteGuard(firstWrite, batch.statements.size(), runEnabled);
                    } else {
                        batch.statements[firstWrite].code.insert(0, openGuard(runEnabled) + preparation);
                        batch.statements.back().code += closeGuard;
                    }
                } else {
                    batch.statements[first].code.insert(0, preparation);
                }
                if (i == run.end) {
                    // A sole branched run owns every publication. Finish any
                    // merged commits inside it before flushing their masks.
                    const bool flush = tail.begin == partition::noNode && guards.runs.size() == 1 &&
                        guards.shared.empty() && i == operations.size() && canFlushInside(run.begin);
                    if (!slots && !flush) batch.statements.back().code += closeGuard;
                    if (slots && eventTwoLayer && run.producers.size() + (run.end - run.begin) >= 16) endSegment();
                    finishWrites();
                    if (flush) closeWriteGuard(true);
                    ++runIndex;
                }
                continue;
            }
            if (!provenance && immediate(op)) {
                const bool edge = isEdgeDrivenCall(graph, op);
                std::vector<OperationId> tasks{op};
                const auto tableTask = [&](OperationId task) {
                    return shape_detail::useTaskArgumentTable(graph.opOperands(task).size() - 2,
                        readAttribute<std::string>(graph, task, sim::kLiteralFormat).has_value());
                };
                // A large argument table needs an independent source-size cut.
                const auto stop = tableTask(op) ? i : begin + std::min(chunkEnd - begin, segmentMaxOps);
                for (auto j = i; j < stop && tasks.size() < 64 && !barrier(j); ++j) {
                    const auto next = operations[j];
                    const auto kind = graph.opKind(next);
                    if ((local && rewrites[j].omit) || (decoders && decoders->familyByOperation.contains(next)) ||
                        guardedLoads.contains(j) || guardedConditions.contains(j) || guards.producers.contains(next))
                        break;
                    if (immediate(next)) {
                        // Same pulse identity and edge class imply identical
                        // fire and reactivation expressions in this scope.
                        if (tableTask(next) || edge != isEdgeDrivenCall(graph, next) ||
                            (edge && graph.opOperands(next).front() != graph.opOperands(op).front())) break;
                        tasks.push_back(next);
                        i = j + 1;
                    } else if (isCall(kind) || isWrite(kind) || kind == grh::op::combArrayUpdate ||
                               kind == simplify::fixedPoint || operationEffect(graph, next) != OpEffect::Pure ||
                               std::ranges::any_of(graph.opResults(next), [&](auto result) {
                                   return guards.deferred.contains(result) || guards.sharedValues.contains(result);
                               })) {
                        break;
                    }
                }
                // Only the emitted pure computations move. Preserve the exact
                // scheduled sequence, including intervening IDs, for verify-plan.
                Statement group{op, {}, {operations.begin() + begin + 1, operations.begin() + i}};
                for (auto j = begin; j < i; ++j) {
                    const auto member = operations[j];
                    if (local) {
                        const auto it = local->provenanceAliases.find(member);
                        if (it != local->provenanceAliases.end())
                            group.provenanceOperations.insert(group.provenanceOperations.end(),
                                                              it->second.begin(), it->second.end());
                    }
                    if (graph.opKind(member) == sim::op::systemTask) continue;
                    auto pure = lower(scope, member, Phase::Compute, false, local ? &rewrites[j] : nullptr);
                    for (const auto& statement : pure.statements) group.code += statement.code;
                    pure.statements.clear();
                    append(batch, std::move(pure));
                }
                group.code += scope.immediateTasks(tasks);
                batch.statements.push_back(std::move(group));
                continue;
            }
            if (!candidate && startsChain(begin)) {
                if (const auto end = chainEnd(begin); end != begin) {
                    i = end;
                    continue;
                }
            }
            if (candidate || guards.producers.contains(op)) {
                const auto producers = producersOf(op);
                const auto preparation = prepareSingle(begin, producers);
                const bool select = !guardedFrameInputs.contains(begin) &&
                                    canUnbranchProducers(graph, operations, producers);
                if (candidate) {
                    batch.statements.push_back({op, scope.write(op, false, {}, preparation, false, false, *candidate,
                                                               select)});
                    finishWrites();
                } else {
                    batch.statements.push_back(scope.guardedWrite(op, preparation, direct(begin), select));
                }
                batch.guardedValues += producers.size();
                continue;
            }
            const auto results = graph.opResults(op);
            if (results.size() == 1 && (guards.deferred.contains(results.front()) ||
                                        guards.sharedValues.contains(results.front()))) {
                // Retain the operation's scheduled position for shape
                // verification. The guarded writer emits its construction.
                batch.statements.push_back({op, "\n"});
                continue;
            }
            if (operations.size() > maxFunctionOps && arrayWrite(graph, states, op)) {
                const auto limit = std::min(chunkEnd, runIndex < guards.runs.size() ? guards.runs[runIndex].begin
                                                                                   : operations.size());
                while (i < limit && arrayWrite(graph, states, operations[i]) &&
                       !guards.producers.contains(operations[i]) && !startsChain(i) &&
                       (sharedIndex == guards.shared.size() || guards.shared[sharedIndex].firstTarget != i) &&
                       (loadIndex == outerLoads.size() || outerLoads[loadIndex]->member != i) &&
                       (conditionIndex == outerConditions.size() || outerConditions[conditionIndex]->member != i)) ++i;
                if (i - begin > maxFunctionOps || (slots && i - begin > 1)) {
                    auto statements = arrayWrites(graph, scope, operations.subspan(begin, i - begin), peeled,
                                                        maxFunctionOps, false, rewriteRange(begin, i - begin),
                                                        eventTwoLayer);
                    for (auto& statement : statements) batch.statements.push_back(std::move(statement));
                    continue;
                }
            }
            for (auto j = begin; j < i; ++j) {
                const auto operation = operations[j];
                const auto* member = local ? &local->members[j] : nullptr;
                if (eventTwoLayer && slots && graph.opKind(operation) == grh::op::combArrayUpdate &&
                    (!member || (!member->replacement && member->expression < 0))) {
                    const auto name = "grh_c_assembly_" + number(operation.index);
                    auto assembly = scope.assembly(operation, name);
                    std::size_t bytes = 0;
                    for (const auto& step : assembly->steps) bytes += step.size();
                    if (bytes > segmentSourceBudget) {
                        // Keep the partial array private until the last update
                        // and carry it across generated functions by reference.
                        const auto accumulator = slots->add(std::move(assembly->type), name);
                        batch.statements.push_back({operation, assignment(accumulator, assembly->initial)});
                        for (auto& step : assembly->steps) {
                            std::size_t offset = 0;
                            while ((offset = step.find(name, offset)) != std::string::npos) {
                                step.replace(offset, name.size(), accumulator);
                                offset += accumulator.size();
                            }
                            batch.statements.push_back({operation, std::move(step)});
                        }
                        batch.statements.push_back({operation, scope.publish(graph.opResults(operation).front(), accumulator)});
                        extraStatements += assembly->steps.size() + 1;
                        continue;
                    }
                }
                if (!initializedConstants.empty() && graph.opResults(operation).size() == 1 &&
                    initializedConstants.contains(graph.opResults(operation).front())) {
                    batch.statements.push_back({operation, "\n"});
                    continue;
                }
                auto lowered = lower(scope, operations[j], Phase::Compute, peeled,
                                     member);
                if (local && !local->provenanceAliases.empty()) {
                    if (const auto common = local->provenanceAliases.find(operations[j]);
                        common != local->provenanceAliases.end()) {
                        for (auto& statement : lowered.statements)
                            statement.provenanceOperations.insert(statement.provenanceOperations.end(),
                                common->second.begin(), common->second.end());
                    }
                }
                append(batch, std::move(lowered));
            }
        }
        if (tail.begin != partition::noNode) closeWriteGuard(privateWrites);
        if (rangeGuarded) closeWriteGuard(false);
        if (slots) endSegment();
        return extraStatements;
    };
    const auto blocks = [maxFunctionOps](std::size_t operations) {
        return operations / maxFunctionOps + (operations % maxFunctionOps != 0);
    };
    const auto eventCount = scopes.ids.empty() ? blocks(eventOps.size()) : scopes.starts.size() - 1;
    const auto outputCount = blocks(schedule.cones.output.size());
    const auto nodeCount = schedule.nodes.size();
    const auto stateCount = schedule.states.size();
    const auto& activitySlots = shape.activity.slots;
    std::vector<ShapeBatch> eventShapes(eventCount), outputShapes(outputCount);
    std::vector<ShapeBatch> nodeShapes(nodeCount), nbaShapes(stateCount);
    const auto lowerCone = [&](std::size_t block, std::span<const OperationId> operations,
                               Phase phase, const ValueNames& persistent, ShapeBatch& batch) {
        const bool planned = phase == Phase::Event && !scopes.ids.empty();
        const auto begin = planned ? scopes.starts[block] : block * maxFunctionOps;
        const auto count = planned ? scopes.starts[block + 1] - begin : std::min(maxFunctionOps, operations.size() - begin);
        const auto members = operations.subspan(begin, count);
        const auto prefix = phase == Phase::Event ? "grh_el_" : eventTwoLayer ? "grh_o_" : "grh_ol_";
        const auto local = localValues(graph, members, persistent, prefix, batch.statements, elements, stringLiterals);
        const auto& imports = phase == Phase::Output ? outputFallback : computeNames;
        const Lowering scope(graph, phase, persistent, imports, states, boundaries, shape.activity, partition::noNode,
                             false, &local, &elements);
        const auto counted = scope.withReadStats(batch.reads).withOutputPublications(publications)
                                  .withSamples(shape.sampling).withStringLiterals(stringLiterals);
        for (const auto operation : members)
            append(batch, lower(counted, operation, phase));
    };
    shape.nodes.resize(nodeCount);
    shape.nodeSegments.resize(nodeCount);
    shape.nodeDispatchStatements.resize(nodeCount);
    shape.nodeUsesActivityTables.resize(nodeCount);
    shape.nodeGates.resize(nodeCount);
    shape.nodePrologues.resize(nodeCount);
    shape.nodeEpilogues.resize(nodeCount);
    if (eventTwoLayer) shape.activity.nodePublications.resize(nodeCount);
    shape.decodeFamilies.resize(schedule.decodeFamilies.size());
    progsynth::DecodeDictionaryPlan decodeDicts;
    if (!schedule.decodeFamilies.empty() && !dynamicCounts && !sampleState &&
        !core::detail::firrtlProvenanceEnabled()) {
        decodeDicts = progsynth::buildDecodeDictionaries(graph, schedule);
        if (!decodeDicts.empty()) {
            shape.declarations.push_back(decodeDicts.emitDeclarations());
            shape.decodeDictDefinitions = decodeDicts.emitDefinitions();
        }
    }
    const auto lowerBatch = [&](std::size_t slot) {
        if (slot < eventCount) {
            lowerCone(slot, eventOps, Phase::Event, eventNames, eventShapes[slot]);
            return;
        }
        slot -= eventCount;
        if (slot < outputCount) {
            lowerCone(slot, schedule.cones.output, Phase::Output, outputNames, outputShapes[slot]);
            return;
        }
        slot -= outputCount;
        if (slot < nodeCount) {
            const auto& node = schedule.nodes[slot];
            auto& batch = nodeShapes[slot];
            if (node.decodeFamily) {
                const auto family = *node.decodeFamily;
                auto& layout = shape.decodeFamilies.at(family);
                const auto& plan = schedule.decodeFamilies.at(family);
                layout = planDecoder(plan, slot, computeNames.at(plan.input), computeNames, boundaries, shape.activity);
                std::string dictLookup;
                if (const auto it = decodeDicts.bindings.find(family); it != decodeDicts.bindings.end()) {
                    if (const auto baseIt = computeNames.find(it->second.baseInput); baseIt != computeNames.end()) {
                        if (auto lk = decodeDicts.emitLookup(family, baseIt->second))
                            dictLookup = std::move(*lk);
                    }
                }
                batch.statements.push_back(lowerDecoder(plan, family, node.members, layout, shape.activity,
                                                        activitySlots[slot], graph, publications, dictLookup));
                shape.nodeGates[slot] = gate(graph, event, detectors(node));
                shape.nodeDispatchStatements[slot] = 1;
                shape.nodeUsesActivityTables[slot] = !layout.words.empty();
                return;
            }
            NodeDecoders decoders;
            std::vector<std::vector<OperationId>> decodeMembers(node.decodeFamilies.size());
            for (std::size_t i = 0; i < node.decodeFamilies.size(); ++i) {
                const auto& rows = schedule.decodeFamilies.at(node.decodeFamilies[i]).rows;
                decodeMembers[i].reserve(rows.size());
                for (const auto& row : rows) decoders.familyByOperation.emplace(row.operation, i);
            }
            std::array<std::size_t, inlineActivityWords + 1> words{};
            std::array<std::uint64_t, inlineActivityWords + 1> backwardMasks{};
            std::size_t wordCount = 0;
            PublicationRows valuePublications, statePublications;
            auto* eventPublications = eventTwoLayer ? &shape.activity.nodePublications[slot] : nullptr;
            shape_detail::PublicationPlanner planner(shape, activitySlots[slot]);
            const auto merged = shape_detail::planMergedWrites(graph, node, shape);
            const auto activitySlot = activitySlots[slot];
            const auto sticky = stickyEnable.find(slot);
            for (const auto op : node.members) {
                // Decoder rows publish through the family's lookup table. A
                // regular write or value site still uses the normal box tail.
                if (!decoders.familyByOperation.empty()) {
                    const auto found = decoders.familyByOperation.find(op);
                    if (found != decoders.familyByOperation.end()) {
                        decodeMembers[found->second].push_back(op);
                        continue;
                    }
                }
                if (partition::isWrite(graph.opKind(op))) {
                    const auto declaration = partition::stateDeclaration(graph, op);
                    if (const auto it = merged.find(declaration);
                        it != merged.end() && op != node.members[it->second.last]) continue;
                    const auto state = states.at(declaration).index;
                    if (shape.activity.transfer(state)) continue;
                    if (shape.activity.states[state].tableBegin != partition::noNode &&
                        !shape.activity.leafReaders.contains(op)) {
                        if (eventPublications) statePublications.try_emplace(state, true);
                        else planPublication(statePublications, state);
                    } else if (eventPublications) {
                        planner.state(graph, op, state, merged.contains(declaration));
                    }
                }
                if (eventPublications && sticky == stickyEnable.end() && isEdgeDrivenCall(graph, op))
                    eventPublications->reactivateSites.push_back(op);
                for (const auto id : graph.opResults(op)) {
                    if (stringLiterals.contains(id) || initializedConstants.contains(id)) continue;
                    const auto boundary = boundaries.find(id);
                    if (boundary == boundaries.end() || schedule.boundaries[boundary->second].producer != slot)
                        continue;
                    const auto& row = shape.activity.values[boundary->second];
                    if (row.fallback != partition::noNode) {
                        if (shape.activity.fallbackHasLiveConsumers(row.fallback)) {
                            if (eventPublications) valuePublications.try_emplace(row.fallback, true);
                            else planPublication(valuePublications, row.fallback);
                        }
                        continue;
                    }
                    if (eventPublications) {
                        planner.value(id, op, boundary->second, storageType(graph, id, &elements));
                        continue;
                    }
                    if (row.readsProducer || wordCount > inlineActivityWords) continue;
                    for (const auto& mask : row.words) {
                        const auto end = words.begin() + wordCount;
                        const auto found = std::find(words.begin(), end, mask.word);
                        if (found == end)
                            words[wordCount++] = mask.word;
                        backwardMasks[found - words.begin()] |= mask.backward;
                        if (wordCount > inlineActivityWords) break;
                    }
                }
            }
            std::vector<ActivityPlan::WordMask> legacyWords;
            if (!eventPublications && wordCount <= inlineActivityWords)
                for (std::size_t i = 0; i < wordCount; ++i)
                    legacyWords.push_back({words[i], UINT64_MAX, backwardMasks[i]});
            if (eventPublications) {
                planner.finish(*eventPublications);
                for (const auto& [row, _] : valuePublications)
                    eventPublications->valueRows.push_back(row);
                for (const auto& [row, _] : statePublications)
                    eventPublications->stateRows.push_back(row);
            }
            const auto& aggregated = eventPublications ? eventPublications->words : legacyWords;
            const auto* rewrite = localPlan ? &localPlan->nodes.at(slot) : nullptr;
            // A local plan precedes shape options. Diagnostics disable merging,
            // and a shorter segment can invalidate a previously legal span.
            const auto mergeLimit = merged.empty() ? 0 : segmentMaxOps;
            const bool reuseGuards = rewrite && rewrite->guards && rewrite->guards->requiredMergeSpan <= mergeLimit;
            const auto fallback = [&] {
                if (reuseGuards) return GuardedWrites{};
                ValueSet decoderInputs;
                for (const auto family : node.decodeFamilies)
                    for (const auto& row : schedule.decodeFamilies[family].rows) {
                        decoderInputs.insert(row.result);
                        decoderInputs.insert(schedule.decodeFamilies[family].input);
                    }
                return planGuardedWrites(graph, node, persistentValues, eventTwoLayer, &decoderInputs,
                                         GuardPurpose::Lowering, mergeLimit);
            }();
            const auto& guards = reuseGuards ? *rewrite->guards : fallback;
            const auto lowerNode = [&](bool splitNode) {
                auto* segments = splitNode ? &shape.nodeSegments[slot] : nullptr;
                SegmentLocals segmentLocals;
                std::vector<std::size_t> ends;
                std::size_t omitted = 0;
                const auto local = splitNode
                    ? segmentValues(graph, node.members, computeNames, elements, guards, rewrite,
                                    segmentLocals, stringLiterals)
                    : localValues(graph, node.members, computeNames, "grh_l_", batch.statements,
                                  elements, stringLiterals, guards.deferred, rewrite, &omitted);
                ValueNames loads, conditions;
                shape.nodeUsesActivityTables[slot] = !valuePublications.empty() || !statePublications.empty();
                const auto& nodeStates = (!islandStates.empty() && schedule.stateCut &&
                                          slot < schedule.stateCut->islandOfNode.size())
                    ? islandStates[schedule.stateCut->islandOfNode[slot]]
                    : states;
                const auto compute = Lowering(graph, Phase::Compute, computeNames, computeNames, nodeStates,
                                              boundaries, shape.activity, activitySlot, !detectors(node).empty(), &local,
                                              &elements, aggregated, &valuePublications, &statePublications,
                                              rewrite, &loads, &conditions)
                                          .withEventValues(eventTwoLayer ? &eventNames : nullptr);
                auto& prologue = shape.nodePrologues[slot];
                auto& epilogue = shape.nodeEpilogues[slot];
                if (eventPublications) {
                    for (std::size_t i = 0; i < eventPublications->groups.size(); ++i) {
                        const auto name = ActivityPlan::changeName(activitySlot, i);
                        const auto field = "std::uint8_t " + name + " = 0;";
                        if (segments) segments->fields.push_back(field);
                        else prologue += field + "\n";
                        epilogue += shape.activity.flushChange(*eventPublications, activitySlot, i,
                                                              segments ? "frame." : "");
                    }
                }
                // Group notifications must reach shared words before their flush.
                for (const auto& word : aggregated)
                    appendActivityAccumulator(shape.activity, activitySlot, word, prologue, epilogue, segments);
                appendPublications(valuePublications, "grh_value_changed_", prologue, epilogue,
                    [&](std::size_t row) { return shape.activity.valueTableChanged(row, activitySlot); }, segments);
                appendPublications(statePublications, "grh_state_changed_", prologue, epilogue,
                    [&](std::size_t state) { return shape.activity.stateChanged(state, activitySlot); }, segments);
                shape.nodeGates[slot] = gate(graph, event, detectors(node));
                const auto scope = compute.withReadStats(batch.reads).withOutputPublications(publications)
                                          .withPublications(planner).withSegmentFrame(splitNode).withSamples(shape.sampling)
                                          .withStickyEnable(sticky != stickyEnable.end())
                                          .withStringLiterals(stringLiterals);
                // Each family reads one common input. Its earliest row follows
                // that input and precedes every row consumer, so one lookup can
                // execute there even when independent operations interleave rows.
                decoders.statements.clear();
                decoders.statements.reserve(node.decodeFamilies.size());
                for (std::size_t i = 0; i < node.decodeFamilies.size(); ++i) {
                    const auto id = node.decodeFamilies[i];
                    const auto& family = schedule.decodeFamilies[id];
                    const auto& members = decodeMembers[i];
                    if (members.empty() || members.size() != family.rows.size())
                        throw std::logic_error("Decoder family members differ from the Compute schedule");
                    auto& layout = shape.decodeFamilies[id];
                    layout = planDecoder(family, slot, scope.storage(family.input), computeNames, boundaries, shape.activity);
                    std::string dictLookup;
                    if (const auto it = decodeDicts.bindings.find(id); it != decodeDicts.bindings.end()) {
                        if (auto lk = decodeDicts.emitLookup(id, scope.value(it->second.baseInput)))
                            dictLookup = std::move(*lk);
                    }
                    decoders.statements.push_back(lowerDecoder(family, id, members, layout, shape.activity,
                                                               activitySlot, graph, publications, dictLookup));
                    shape.nodeUsesActivityTables[slot] |= !layout.words.empty();
                }
                const auto extraStatements = lowerWrites(scope, node.members, batch, false, guards, rewrite,
                    &loads, &conditions, &omitted, splitNode ? &segmentLocals : nullptr, splitNode ? &ends : nullptr,
                    decoders.statements.empty() ? nullptr : &decoders, merged, sticky != stickyEnable.end());
                shape.nodeDispatchStatements[slot] = batch.statements.size() + omitted - extraStatements;
                if (sticky != stickyEnable.end()) {
                    const auto& cut = sticky->second;
                    const auto rearm = shape.activity.rearm(activitySlot);
                    // Reuse a private run/tail only when its guard is exactly OR(cut).
                    const bool same = !splitNode && batch.privateWrites.flushBeforeClose != noNode &&
                        std::ranges::all_of(node.members, [&](OperationId op) {
                            if (!isWrite(graph.opKind(op))) return true;
                            const auto enable = boundaries.find(writeEnable(graph, op));
                            return enable != boundaries.end() && std::ranges::binary_search(cut, enable->second);
                        });
                    if (same) {
                        epilogue += rearm;
                    } else {
                        // R-06b. Guard frame construction, all segments and the flush together.
                        // The cut may stay high even while a local enable is false.
                        std::string predicate;
                        for (const auto index : cut) {
                            if (!predicate.empty()) predicate += " | ";
                            predicate += condition(shape.boundarySlots.at(index));
                        }
                        batch.privateWrites.flushBeforeClose = noNode;
                        prologue.insert(0, openGuard(predicate) + rearm);
                        epilogue += closeGuard;
                    }
                }
                if (segments) {
                    if (eventTwoLayer) ends = limitSegmentSource(batch.statements, ends, segmentMaxOps);
                    else ends = enforceLocalBufferLocks(batch.statements, ends);
                    segmentLocals.finish(batch.statements, std::move(ends), *segments, shape.decodeFamilies,
                                         node.decodeFamilies, eventTwoLayer);
                    if (eventTwoLayer && !shape.sampling && !dynamicCounts && !shape.activity.perfCounters &&
                        !core::detail::firrtlProvenanceEnabled() && segments->ends.size() > 1)
                        segments->taskEnableBoundary = taskReadGuard(graph, node, boundaries);
                }
            };
            std::size_t activeMembers = node.members.size();
            if (eventTwoLayer && segmentLargeSupernodes && activeMembers > segmentMaxOps) {
                activeMembers = 0;
                for (std::size_t i = 0; i < node.members.size(); ++i) {
                    if (rewrite && rewrite->members[i].omit) continue;
                    const auto results = graph.opResults(node.members[i]);
                    if (results.size() == 1 && (guards.deferred.contains(results.front()) ||
                                                guards.sharedValues.contains(results.front()))) continue;
                    if (++activeMembers > segmentMaxOps) break;
                }
            }
            const bool splitByMembers = segmentLargeSupernodes && activeMembers > segmentMaxOps;
            const auto clearNode = [&] {
                batch = {};
                shape.nodePrologues[slot].clear();
                shape.nodeEpilogues[slot].clear();
                shape.nodeSegments[slot] = {};
            };
            if (!splitByMembers) {
                lowerNode(false);
                if (!eventTwoLayer || !segmentLargeSupernodes) return;
                std::size_t bytes = shape.nodePrologues[slot].size() + shape.nodeEpilogues[slot].size();
                std::size_t selects = 0;
                for (const auto& statement : batch.statements) {
                    bytes += statement.code.size();
                    selects += selectCount(statement);
                }
                if (selects <= segmentCellSelects && bytes <= segmentSourceBudget &&
                    (batch.statements.size() <= segmentLimbStatements ||
                    std::ranges::count_if(batch.statements, usesLimbLoad) <=
                        static_cast<std::ptrdiff_t>(segmentLimbStatements))) return;
                clearNode();
            }
            lowerNode(true);
            // A single indivisible statement can exceed either budget.
            // No value needs frame storage unless it crosses a real cut.
            if (shape.nodeSegments[slot].ends.size() <= 1) {
                clearNode();
                lowerNode(false);
            }
            return;
        }
        slot -= nodeCount;
        lowerWrites(nba.withReadStats(nbaShapes[slot].reads), schedule.states[slot].nba, nbaShapes[slot], true, {});
    };
    const auto firstNode = eventCount + outputCount;
    const auto total = firstNode + nodeCount + stateCount;
    simplify::parallelFor(total, threads, lowerBatch);

    std::unordered_set<std::string> declarations;
    mergeCone(shape, shape.event, shape.eventBlockEnds, eventShapes, declarations);
    mergeCone(shape, shape.output, shape.outputBlockEnds, outputShapes, declarations);
    if (!schedule.cones.activityDrivenOutputs) {
        for (const auto& port : outputs) {
            const auto member = addPublicPort(shape, graph, port, ports, false);
            auto code = stringLiterals.contains(port.value) ? assignment(member, output.value(port.value)) :
                outputCode(member, output.storage(port.value), graph.valueLogicalType(port.value));
            shape.afterOutput.push_back({{}, std::move(code), {}, port.value});
        }
    }
    std::unordered_set<int64_t> writeGroupIds;
    if (eventTwoLayer) shape.activity.publications.reactivateSites = 0;
    for (std::size_t i = 0; i < nodeCount; ++i) {
        writeGroupIds.insert(nodeShapes[i].writeGroupIds.begin(), nodeShapes[i].writeGroupIds.end());
        finishBatch(shape, nodeShapes[i], declarations);
        shape.nodes[i] = std::move(nodeShapes[i].statements);
        if (nodeShapes[i].privateWrites.flushBeforeClose != partition::noNode)
            shape.privateWrites.emplace(i, std::move(nodeShapes[i].privateWrites));
        else if (stickyEnable.contains(i) && (!nodeShapes[i].privateWrites.index.empty() ||
                                             !nodeShapes[i].privateWrites.controls.empty()))
            shape.stickyWrites.emplace(i, std::move(nodeShapes[i].privateWrites));
        if (eventTwoLayer)
            shape.activity.publications.reactivateSites += shape.activity.nodePublications[i].reactivateSites.size();
        if (std::ranges::any_of(schedule.nodes[i].members, [&](OperationId op) {
            return isInputSample(graph, op);
        })) {
            // Sample sources are rearmed on every evaluation, even when
            // all port values except the clock are unchanged.
            shape.primaryClock.reset();
            activateSampleNode(shape, activitySlots[i]);
        }
    }
    shape.rewrites.writeGroups = writeGroupIds.size();
    shape.nba.resize(stateCount);
    // All parallel NBA operations are register writes. Their first
    // operand is a stable Event predicate, including combined triggers.
    if (eventTwoLayer && schedule.mtasks) {
        ValueSet triggers;
        for (const auto& state : schedule.states) {
            for (const auto op : state.nba) {
                if (graph.opKind(op) == sim::op::latchWritePort) continue;
                const auto fire = graph.opOperands(op).front();
                if (triggers.insert(fire).second) shape.nbaTriggers.push_back(nba.value(fire));
            }
        }
    }
    for (std::size_t i = 0; i < stateCount; ++i) {
        finishBatch(shape, nbaShapes[i], declarations);
        shape.nba[i] = std::move(nbaShapes[i].statements);
    }
    if (schedule.demand) {
        for (auto w : schedule.demand->writers) {
            auto a = graph.opOperands(w);
            const auto& target = states.at(stateDeclaration(graph,w));
            auto cell = target.member;
            auto delta = computeNames.at(a[2]);
            auto clear = nba.value(a[1]);
            auto fire = nba.value(a[0]);
            const auto resetValue = schedule.demand->resetValues.at(w);
            shape.bank.push_back({target.index,fire,clear,cell,delta,resetValue});
            auto& body = shape.nba.at(target.index);
            body = {{w, "if (has_event && " + fire + ") " + cell + " = " + clear + " ? " + hexWord(resetValue) + " : " +
                        cell + " + " + delta + ";\n"}};
        }
    }
    // Compute semantic event-gating over the original complete NBA set before any sparse split.
    shape.allNbaEventGated = eventTwoLayer &&
        std::ranges::all_of(shape.nba, [](const auto& list) {
            return std::ranges::all_of(list, [](const auto& s) {
                return s.code.find("has_event") != std::string::npos;
            });
        });

    // Freeze and verify emitter-side P4D Owner-Local Sparse Commit lowering (keeping shape.nba intact for fallback).
    if (candidateSparsePlan && schedule.mtasks) {
        const auto& sp = *candidateSparsePlan;
        const auto& tasks = schedule.mtasks->tasks;
        const std::size_t taskCount = tasks.size();
        std::vector<std::uint32_t> nodeToTask(schedule.nodes.size(), UINT32_MAX);
        for (const auto& task : tasks) {
            for (auto node : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
                if (node < nodeToTask.size()) nodeToTask[node] = static_cast<std::uint32_t>(task.id);
        }
        std::size_t maxOpIndex = 0;
        for (auto op : graph.operations()) maxOpIndex = std::max<std::size_t>(maxOpIndex, op.index);
        std::vector<std::uint32_t> opToTask(maxOpIndex + 1, UINT32_MAX);
        for (std::size_t n = 0; n < schedule.nodes.size(); ++n) {
            const auto tid = nodeToTask[n];
            if (tid == UINT32_MAX) continue;
            for (auto op : schedule.nodes[n].members)
                if (op.index < opToTask.size()) opToTask[op.index] = tid;
            const auto mapFamily = [&](std::size_t famId) {
                for (const auto& row : schedule.decodeFamilies.at(famId).rows) {
                    const auto d = graph.valueDef(row.result);
                    if (d && d.index < opToTask.size()) opToTask[d.index] = tid;
                }
            };
            if (schedule.nodes[n].decodeFamily) mapFamily(*schedule.nodes[n].decodeFamily);
            for (const auto famId : schedule.nodes[n].decodeFamilies) mapFamily(famId);
        }
        std::vector<bool> keepAll(taskCount, true);
        const auto allPreds = projectMTaskPredecessors(graph, schedule, keepAll);
        MTaskOrder allOrder;
        allOrder.include(allPreds, keepAll);

        std::unordered_set<OperationId, OperationIdHash> eventOpsSet(
            schedule.cones.event.begin(), schedule.cones.event.end());
        std::unordered_set<std::size_t> bankStateSet;
        for (const auto& b : shape.bank) bankStateSet.insert(b.state);
        // Any value already bound in persistent computeNames/eventNames whose defining op is
        // outside Compute (e.g. input port, constant, event detector) is immutable throughout Phase 1.
        // Any Compute-produced operand (including materialized registerReadPort boundaries) is
        // immutable once its producing MTask pt <= anchor completes!
        const auto operandSafeAtAnchor = [&](ValueId val, std::uint32_t anchor) -> bool {
            if (stringLiterals.contains(val)) return true;
            const auto def = graph.valueDef(val);
            if (!def) return true; // Graph input / port.
            const auto kind = graph.opKind(def);
            if (kind == grh::op::constant) return true;
            if (eventOpsSet.contains(def)) return eventNames.contains(val) || computeNames.contains(val);
            if (def.index < opToTask.size() && opToTask[def.index] != UINT32_MAX) {
                const auto pt = opToTask[def.index];
                if (pt > anchor || (pt != anchor && !allOrder.ordered(pt, anchor))) return false;
                return computeNames.contains(val) || eventNames.contains(val);
            }
            // Pre-Compute persistent values (e.g. input cone ops / port aliases) stored in computeNames/eventNames.
            return computeNames.contains(val) || eventNames.contains(val);
        };

        Shape::SparseCommitLowering lowering;
        lowering.enabled = true;
        lowering.dynamicMaskEnabled = sp.dynamicMaskEnabled;
        lowering.changeFilterEnabled = sp.changeFilterEnabled;
        lowering.fireValue = sp.fireValue;
        lowering.fireExpr = nba.value(sp.fireValue);
        lowering.simThreads = schedule.simThreads;
        lowering.numCcds = sp.numCcds;
        lowering.lanes.resize(schedule.simThreads);
        for (std::size_t t = 0; t < schedule.simThreads; ++t) {
            lowering.lanes[t].lane = static_cast<std::uint32_t>(t);
            lowering.lanes[t].ccd = static_cast<std::uint32_t>(
                std::min<std::size_t>(sp.numCcds - 1, t / sp.coresPerCcd));
        }
        lowering.byAnchor.resize(taskCount);
        lowering.isSparseState.assign(stateCount, 0);
        lowering.isBankState.assign(stateCount, 0);
        lowering.isLegacyState.assign(stateCount, 0);
        for (const auto bState : bankStateSet)
            if (bState < stateCount) lowering.isBankState[bState] = 1;

        static constexpr std::array<std::string_view, 4> kTypedField = {"next8", "next16", "next32", "next64"};
        for (const auto& st : sp.states) {
            if (st.stateIndex >= stateCount || bankStateSet.contains(st.stateIndex)) continue;
            if (st.anchorTask >= taskCount || !tasks[st.anchorTask].fixedWorker) continue;
            if (tasks[st.anchorTask].thread != st.ownerLane || st.ownerLane >= schedule.simThreads) continue;
            const auto args = graph.opOperands(st.writeOp);
            if (args.empty() || args[0] != sp.fireValue) continue;
            bool allOpsSafe = true;
            for (auto val : args) {
                if (!operandSafeAtAnchor(val, st.anchorTask)) {
                    allOpsSafe = false;
                    break;
                }
            }
            if (!allOpsSafe) continue;

            auto& lane = lowering.lanes[st.ownerLane];
            const auto wIdx = static_cast<std::uint8_t>(st.widthClass);
            const std::uint32_t slotInOwner = lane.stateCount++;
            const std::uint32_t dirtyWord = slotInOwner >> 6;
            const std::uint64_t dirtyBit = UINT64_C(1) << (slotInOwner & 63U);
            const std::uint32_t localTypedIndex = lane.typedCounts[wIdx]++;

            const std::string stageNextExpr =
                "grh_sl." + std::string(kTypedField[wIdx]) + "[" + std::to_string(localTypedIndex) + "]";
            const std::string addedVar = "grh_sd_" + std::to_string(dirtyWord);
            const std::string commitNextExpr =
                "grh_sl." + std::string(kTypedField[wIdx]) + "[" + std::to_string(localTypedIndex) + "]";

            Shape::SparseCommitEntry entry;
            entry.stateIndex = st.stateIndex;
            entry.declaration = st.declaration;
            entry.writeOp = st.writeOp;
            entry.widthClass = wIdx;
            entry.bitWidth = st.bitWidth;
            entry.ownerLane = st.ownerLane;
            entry.ownerCcd = st.ownerCcd;
            entry.anchorTask = st.anchorTask;
            entry.slotInOwner = slotInOwner;
            entry.dirtyWord = dirtyWord;
            entry.dirtyBit = dirtyBit;
            entry.localTypedIndex = localTypedIndex;
            entry.logicalNextPoolIndex = st.nextPoolIndex;
            entry.allowChangeFilter = st.allowChangeFilter && sp.changeFilterEnabled;
            entry.stageCode = nba.lowerSparseStage(
                st.writeOp, stageNextExpr, addedVar, dirtyBit, entry.allowChangeFilter, /*omitFireGuard=*/true);
            entry.commitCode = nba.lowerSparseCommit(st.writeOp, commitNextExpr, entry.allowChangeFilter);

            const auto entryIdx = static_cast<std::uint32_t>(lowering.entries.size());
            lowering.entries.push_back(std::move(entry));
            lane.entryIndices.push_back(entryIdx);
            lowering.byAnchor[st.anchorTask].push_back(entryIdx);
            lowering.isSparseState[st.stateIndex] = 1;
        }
        for (auto& lane : lowering.lanes)
            lane.dirtyWords = (lane.stateCount + 63U) / 64U;
        for (std::size_t s = 0; s < stateCount; ++s) {
            if (!shape.nba[s].empty() && !lowering.isSparseState[s] && !lowering.isBankState[s])
                lowering.isLegacyState[s] = 1;
        }
        if (!lowering.entries.empty())
            shape.sparseCommit = std::move(lowering);
    }
    return shape;
}

} // namespace

ElementWidths planElements(const Graph& graph)
{
    return ElementPlanner(graph).run();
}

Shape planShape(const Design& design, const Graph& graph, const Schedule& schedule,
                std::size_t threads, std::size_t maxFunctionOps, bool dynamicCounts,
                const LocalPlan* localPlan, bool preciseRoundContinuation,
                bool activityWordRegisters, bool elidePerfCounters, bool segmentLargeSupernodes,
                bool sampleState, std::optional<std::size_t> requestedSegmentMaxOps,
                bool gsimByteDispatch, bool backdoor, std::string_view publicTop,
                const guide::Model* guideModel) {
    const auto eventTwoLayer = schedule.partitionMode == PartitionMode::EventTwoLayer;
    // The replicated reductions can otherwise form very large scheduling
    // DAGs even with vectorization disabled.
    const auto limit = (schedule.stateCut && !schedule.stateCut->hierarchical) ? 1024u : 4096u;
    const auto segmentMaxOps = requestedSegmentMaxOps.value_or(eventTwoLayer ? limit : maxFunctionOps);
    if (segmentMaxOps == 0)
        throw std::invalid_argument("F54 segment operation limit must be positive");
    Shape shape;
    runAgenda(std::span<const AgendaStep<ShapeStep>>{shapeAgenda}, [&](const auto& step) {
        switch (step.work) {
        case ShapeStep::PlanStorageAndScopes: {
            Boundaries boundaries;
            boundaries.reserve(schedule.boundaries.size());
            for (std::size_t i = 0; i < schedule.boundaries.size(); ++i)
                boundaries.emplace(schedule.boundaries[i].value, i);
            ActivityPlan::StickyEnables stickyEnable;
            if (eventTwoLayer && gsimByteDispatch && !dynamicCounts && elidePerfCounters && !sampleState &&
                !core::detail::firrtlProvenanceEnabled())
                stickyEnable = shape_detail::planStickyEnables(graph, schedule, boundaries);
            shape = planStorageAndScopes(design, graph, schedule, threads, maxFunctionOps, segmentMaxOps,
                                         dynamicCounts, localPlan, preciseRoundContinuation, activityWordRegisters,
                                         elidePerfCounters, segmentLargeSupernodes, sampleState, gsimByteDispatch,
                                         boundaries, std::move(stickyEnable), backdoor, publicTop, guideModel);
            break;
        }
        }
    });
    return shape;
}

} // namespace wolvrix::lib::transform::partition
