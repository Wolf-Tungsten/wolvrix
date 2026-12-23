#include "shape-decisions.hpp"

#include "../grhsim-simplify/local-rules.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <tuple>

namespace wolvrix::lib::transform::partition::shape_detail {
namespace {

using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;
using Cut = std::vector<std::size_t>;
using Operations = std::unordered_set<OperationId, OperationIdHash>;

bool include(Cut& cut, const Cut& other)
{
    if (other.empty()) return false;
    for (const auto index : other) {
        const auto it = std::ranges::lower_bound(cut, index);
        if (it != cut.end() && *it == index) continue;
        if (cut.size() == StickyLimits::maxCut) return false;
        cut.insert(it, index);
    }
    return true;
}

struct EnablePlanner {
    const Graph& graph;
    const Schedule& schedule;
    const Boundaries& boundaries;
    ValueSet decoded, outputs;
    std::unordered_map<OperationId, const State*, OperationIdHash> states;

    auto cost(const Cut& cut) const
    {
        std::size_t fanout = 0, total = 0;
        bool decoder = true;
        for (const auto index : cut) {
            const auto& row = schedule.boundaries[index];
            decoder &= decoded.contains(row.value);
            fanout = std::max(fanout, row.consumers.size());
            total += row.consumers.size();
        }
        return std::tuple{!decoder, fanout, cut.size(), total};
    }

    // A nonempty cut proves that its all-zero assignment forces value to zero.
    // Never cross an external boundary to look for a cheaper, unsampled factor.
    Cut trace(ValueId value, NodeId node, const Operations& local, unsigned depth) const
    {
        if (!simplify::nativeScalar(graph, value) || graph.valueWidth(value) < 1 ||
            simplify::logicConstant(graph, value))
            return {};
        if (const auto it = boundaries.find(value); it != boundaries.end()) {
            if (schedule.boundaries[it->second].producer == node) return {};
            const auto def = graph.valueDef(value);
            if (def && isRead(graph.opKind(def))) return {};
            return {it->second};
        }
        const auto op = graph.valueDef(value);
        if (!depth || !local.contains(op)) return {};
        const auto kind = graph.opKind(op);
        const auto args = graph.opOperands(op);
        const auto child = [&](std::size_t i) { return trace(args[i], node, local, depth - 1); };
        if (kind == grh::op::assign || kind == grh::op::reduceOr) return child(0);
        if (kind == grh::op::ne) {
            if (simplify::constantZero(graph, args[1])) return child(0);
            if (simplify::constantZero(graph, args[0])) return child(1);
        }
        if (kind == grh::op::bitAnd || kind == grh::op::logicAnd ||
            (kind == grh::op::mux && simplify::constantZero(graph, args[2]))) {
            auto a = child(0);
            auto b = child(1);
            if (a.empty()) return b;
            if (b.empty()) return a;
            const auto left = cost(a), right = cost(b);
            if (std::tie(left, a) <= std::tie(right, b)) return a;
            return b;
        }
        if (kind == grh::op::bitOr || kind == grh::op::logicOr) {
            auto result = child(0);
            if (!result.empty() && include(result, child(1))) return result;
        }
        return {};
    }

    bool profitable(const Cut& cut, const ValueSet& data, const Operations& reads, bool hasCalls) const
    {
        // Low fanout alone also selects almost-always-on reductions and inverted stalls.
        bool allDecoded = true;
        for (const auto index : cut) {
            const auto& row = schedule.boundaries[index];
            if (row.consumers.size() > StickyLimits::maxFanout) return false;
            if (decoded.contains(row.value)) continue;
            allDecoded = false;
            const auto op = graph.valueDef(row.value);
            if (!op) {
                if (hasCalls) return false;
                continue;
            }
            const auto kind = graph.opKind(op);
            if (kind != grh::op::bitAnd && kind != grh::op::logicAnd && kind != grh::op::mux)
                return false;
        }
        // Prefer removing a whole subscription, a broadcast input, or a large bundle.
        const auto suppressed = data.size() + reads.size();
        if (allDecoded) return suppressed >= StickyLimits::minDecodedSources;
        if (suppressed < StickyLimits::minSources) return false;
        if (suppressed >= StickyLimits::largeBundle) return true;
        const auto beneficial = [](std::size_t n) { return n == 1 || n >= StickyLimits::broadcast; };
        for (const auto value : data)
            if (beneficial(schedule.boundaries[boundaries.at(value)].consumers.size())) return true;
        for (const auto state : reads)
            if (beneficial(states.at(state)->readers.size())) return true;
        return false;
    }

    Cut plan(NodeId id, std::size_t segmentMaxOps) const
    {
        const auto& node = schedule.nodes[id];
        if (!node.snEvent || node.snEvent->kind != EventKind::Gate || node.snEvent->detectors.size() != 1 ||
            node.decodeFamily || !node.decodeFamilies.empty())
            return {};
        const auto detector = node.snEvent->detectors.front();
        if (graph.opKind(detector) != sim::op::edgeDetect) return {};
        ValueSet enables;
        bool hasWrites = false, hasCalls = false;
        for (const auto op : node.members) {
            const auto kind = graph.opKind(op);
            if (!isWrite(kind)) {
                if (kind == sim::op::systemTask && !isDelayedDisplay(graph, op) && graph.opResults(op).empty()) {
                    const auto process = readAttribute<std::string>(graph, op, "procKind");
                    const auto args = graph.opOperands(op);
                    if (hasWrites || process == "initial" || process == "final" ||
                        args.size() < 2 || graph.valueDef(args[0]) != detector)
                        return {};
                    const auto enable = args[1];
                    if (simplify::logicConstant(graph, enable)) return {};
                    hasCalls = true;
                    enables.insert(enable);
                    continue;
                }
                if (isCall(kind) || kind == sim::op::systemFunction || kind == grh::op::systemFunction ||
                    !simplify::removableLocally(graph, op))
                    return {};
                continue;
            }
            if (hasCalls || node.members.size() > segmentMaxOps) return {};
            const bool array = kind == sim::op::registerWriteArrayPort || kind == sim::op::registerWriteArrayMaskPort;
            const bool mask = kind == sim::op::registerWriteMaskPort || kind == sim::op::registerWriteArrayMaskPort;
            if (kind != sim::op::registerWritePort && !array && !mask) return {};
            const auto args = graph.opOperands(op);
            if (args.size() < 3u + array + mask || graph.valueDef(args[0]) != detector) return {};
            const auto state = states.find(stateDeclaration(graph, op));
            if (state == states.end() || !state->second->nba.empty() ||
                state->second->writers.size() != 1 || state->second->writers.front() != id)
                return {};
            const auto enable = writeEnable(graph, op);
            if (simplify::logicConstant(graph, enable)) return {};
            hasWrites = true;
            enables.insert(enable);
        }
        if ((hasWrites == hasCalls) || enables.empty()) return {};

        const Operations local(node.members.begin(), node.members.end());
        Cut cut;
        const unsigned depth = hasCalls ? 0u : 10u;
        for (const auto enable : enables)
            if (!include(cut, trace(enable, id, local, depth))) return {};
        ValueSet data;
        Operations reads;
        for (const auto op : node.members) {
            for (const auto result : graph.opResults(op)) {
                if (boundaries.contains(result) || outputs.contains(result)) return {};
                for (const auto use : graph.valueUsers(result))
                    if (!local.contains(use.operation)) return {};
            }
            if (isRead(graph.opKind(op))) {
                const auto state = stateDeclaration(graph, op);
                if (!states.contains(state)) return {};
                reads.insert(state);
            }
            for (const auto value : activityOperands(graph, op))
                if (boundaries.contains(value) && !simplify::logicConstant(graph, value)) data.insert(value);
        }
        for (const auto index : cut)
            if (!data.erase(schedule.boundaries[index].value)) return {};
        if (!profitable(cut, data, reads, hasCalls)) return {};
        return cut;
    }
};

} // namespace

emit::ActivityPlan::StickyEnables planStickyEnables(const Graph& graph, const Schedule& schedule,
                                                   const Boundaries& boundaries, std::size_t segmentMaxOps)
{
    EnablePlanner planner{graph, schedule, boundaries, {}, {}, {}};
    for (const auto& family : schedule.decodeFamilies)
        if (family.rows.size() >= minDecodeRows)
            for (const auto& row : family.rows) planner.decoded.insert(row.result);
    for (const auto& port : graph.outputPorts()) planner.outputs.insert(port.value);
    for (const auto& port : graph.inoutPorts()) {
        planner.outputs.insert(port.out);
        planner.outputs.insert(port.oe);
    }
    for (const auto& state : schedule.states) planner.states.emplace(state.declaration, &state);
    emit::ActivityPlan::StickyEnables result;
    for (const auto id : schedule.compute)
        if (auto cut = planner.plan(id, segmentMaxOps); !cut.empty())
            result.emplace(id, std::move(cut));
    return result;
}

} // namespace wolvrix::lib::transform::partition::shape_detail
