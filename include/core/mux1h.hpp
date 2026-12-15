#pragma once

#include "core/grh.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::mux1h
{
    struct Selector
    {
        grh::ValueId value;
        bool selectOnTrue = true;
        bool isMaskWord0 = false;
    };

    struct Arm
    {
        Selector selector;
        grh::ValueId data;
        bool interchangeable = false;
        bool fromMux = false;
    };

    // Non-mutating normal form. A read is the OR of all enabled arms, including
    // zero and multi-hot cases. Only its root and external operands remain live
    // in the cost graph. Keep the source IDs for replication and PGO attribution.
    struct TableRead
    {
        std::vector<Arm> arms;
        std::vector<grh::OperationId> internals;
    };

    // The caller owns boundary/liveness checks, zero proofs and broadcast
    // peeling. Never absorb a shared intermediate or an observable port.
    template<class Available, class Zero, class Broadcast>
    std::optional<TableRead> analyze(const grh::Graph &graph, grh::OperationId root,
                                     Available available, Zero isZero, Broadcast broadcast)
    {
        using namespace grh;
        if (graph.opKind(root) != OperationKind::kOr) return std::nullopt;
        const auto args = graph.opOperands(root);
        const auto results = graph.opResults(root);
        if (args.size() != 2 || results.size() != 1 || !results[0].valid() ||
            graph.valueType(results[0]) != ValueType::Logic) return std::nullopt;
        const auto width = graph.valueWidth(results[0]);
        if (width < 1) return std::nullopt;
        const auto logic = [&](ValueId v, int32_t bits) {
            return v.valid() && graph.valueType(v) == ValueType::Logic && graph.valueWidth(v) == bits;
        };
        TableRead read;
        std::vector<ValueId> pending{args[1], args[0]};
        std::unordered_set<OperationId, OperationIdHash> visited;
        while (!pending.empty())
        {
            const auto v = pending.back();
            pending.pop_back();
            if (!logic(v, width) || graph.valueIsInput(v) || graph.valueIsOutput(v) ||
                graph.valueIsInout(v) || graph.valueUsers(v).size() != 1) return std::nullopt;
            const auto id = graph.valueDef(v);
            if (!id.valid() || !available(id, v) || graph.opResults(id).size() != 1 ||
                !visited.insert(id).second) return std::nullopt;
            const auto kind = graph.opKind(id);
            const auto ops = graph.opOperands(id);
            read.internals.push_back(id);
            if (kind == OperationKind::kOr && ops.size() == 2)
            {
                pending.push_back(ops[1]);
                pending.push_back(ops[0]);
            }
            else if (kind == OperationKind::kMux && ops.size() == 3 && logic(ops[0], 1) &&
                     logic(ops[1], width) && logic(ops[2], width) && isZero(ops[2]))
            {
                read.arms.push_back({{ops[0]}, ops[1], width == 1, true});
            }
            else if (kind == OperationKind::kAnd && ops.size() == 2 &&
                     logic(ops[0], width) && logic(ops[1], width))
            {
                if (width == 1)
                {
                    read.arms.push_back({{ops[0]}, ops[1], true});
                    continue;
                }
                const auto arm = broadcast(id, ops[0], ops[1]);
                if (!arm) return std::nullopt;
                read.arms.push_back(*arm);
            }
            else return std::nullopt;
        }
        if (read.arms.size() < 16) return std::nullopt;
        return read;
    }

    // Shared by the pre-cut layout estimate and the PGOL cost of concrete runs.
    struct ScanCost
    {
        double data = 0.0;
        bool iterates = false;

        void directMask(std::size_t groups) { data += 0.55 * std::max<std::size_t>(1, groups); }
        void table() { iterates = true; data += 0.90; }
        void gather(std::size_t arms)
        {
            iterates = true;
            data += 1.85 + 0.025 * std::min<std::size_t>(arms, 64);
        }
        void postGate() { data += 0.40; }
        double units(bool wordSlice, std::size_t arms) const
        {
            const auto words = (arms + 63) / 64;
            const double setup = wordSlice ? 0.75 : 0.90 * words + (words > 1 ? 1.0 : 0.0);
            return setup + (iterates ? 0.75 : 0.0) + data;
        }
        static double fallback(std::size_t arms, double words, double outputs)
        {
            return 2.5 + 1.50 * words + 0.03 * std::min<std::size_t>(arms, 64) * outputs;
        }
    };
}
