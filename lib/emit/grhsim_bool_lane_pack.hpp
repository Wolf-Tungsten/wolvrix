// Pure planner for temporary Boolean words. Rows are in the emitter's execution
// order, including the actual mux arm and the epoch between observable effects.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::emit::bool_lanes
{
    using Id = uint32_t;
    enum class Kind
    {
        Other,
        And,
        Or,
        Xor,
        Not,
        Concat,
        ReduceAnd,
        ReduceOr,
        Count,
        Slice,
        Constant
    };
    inline Kind kindFromName(std::string_view name)
    {
        if (name == "kAnd")
            return Kind::And;
        if (name == "kOr")
            return Kind::Or;
        if (name == "kXor")
            return Kind::Xor;
        if (name == "kNot")
            return Kind::Not;
        if (name == "kConcat")
            return Kind::Concat;
        if (name == "kReduceAnd")
            return Kind::ReduceAnd;
        if (name == "kReduceOr")
            return Kind::ReduceOr;
        if (name == "kCountOnes")
            return Kind::Count;
        if (name == "kSliceStatic")
            return Kind::Slice;
        if (name == "kConstant")
            return Kind::Constant;
        return Kind::Other;
    }
    enum Flags : unsigned
    {
        Stored = 1,
        Public = 2,
        Event = 4,
        Owned = 8,
        Barrier = 16,
        Alias = 32,
        OneBit = 64
    };
    struct Row
    {
        Id op{}, value{};
        Kind kind{};
        unsigned width{}, epoch{};
        uint64_t arm{};
        unsigned flags{}, uses{};
        int64_t slot = -1;
        std::string symbol, source, attr;
        std::vector<Id> args;
    };
    inline bool bitOp(const Row &r)
    {
        return (r.flags & OneBit) && r.kind >= Kind::And && r.kind <= Kind::Not &&
               r.args.size() == (r.kind == Kind::Not ? 1u : 2u);
    }
    inline bool plain(const Row &r)
    {
        return !(r.flags & (Owned | Public | Event | Barrier | Alias));
    }
    inline bool privateValue(const Row &r)
    {
        return !(r.flags & Stored) && r.uses == 1 && plain(r);
    }
    inline bool terminal(Kind k)
    {
        return k == Kind::ReduceAnd || k == Kind::ReduceOr || k == Kind::Count;
    }
    struct Word
    {
        Kind kind = Kind::Other; // Other gathers the individual leaf bits.
        std::vector<Id> values;
        int left = -1, right = -1;
        Id sliceSource{};
        int sliceStart = -1;
        bool broadcast = false;
    };
    struct Pack
    {
        std::vector<Word> words;
        std::vector<Id> members, roots;
        std::vector<Id> absorbedSinks;
        Id anchor{}, sink{};
        Kind sinkKind = Kind::Other;
        unsigned levels{}, scalarCost{}, packedCost{}, extracts{}, gatheredBits{}, gatherOps{}, broadcastOps{};
        bool named = false;
    };
    struct Plan
    {
        std::vector<Pack> packs;
        std::map<std::string, uint64_t> counters;
    };

    class Planner
    {
        const std::vector<Row> &rows;
        std::unordered_map<Id, size_t> defs;
        std::unordered_map<Id, std::vector<size_t>> users;
        std::unordered_set<Id> taken, boundaryValues;
        std::vector<unsigned> depth;
        Plan plan;
        bool guarded;
        const Row *def(Id v) const
        {
            auto i = defs.find(v);
            return i == defs.end() ? nullptr : &rows[i->second];
        }
        bool available(const Row &r) const
        {
            return bitOp(r) && plain(r) && !taken.contains(r.op);
        }
        static bool sameScope(const Row &a, const Row &b)
        {
            return a.epoch == b.epoch && a.arm == b.arm;
        }

        // Build producers in the order required by their consumers. An internal
        // node must have a single private use; fanout becomes a charged boundary.
        int word(Pack &p, const std::vector<Id> &lanes, const Row &scope, bool root, std::unordered_set<Id> &seen,
                 unsigned level)
        {
            const Row *first = def(lanes.front());
            bool internal = first && available(*first);
            std::unordered_set<Id> unique;
            for (Id v : lanes)
            {
                const Row *r = def(v);
                if (!r || !internal || r->kind != first->kind || !available(*r) || !sameScope(scope, *r) ||
                    (!root && !privateValue(*r)) || seen.contains(v) || !unique.insert(v).second)
                {
                    internal = false;
                    break;
                }
            }
            Word w;
            w.values = lanes;
            if (internal)
            {
                p.levels = std::max(p.levels, level);
                p.scalarCost += lanes.size();
                ++p.packedCost;
                w.kind = first->kind;
                for (Id v : lanes)
                {
                    seen.insert(v);
                    p.members.push_back(def(v)->op);
                }
                for (size_t operand = 0; operand < first->args.size(); ++operand)
                {
                    std::vector<Id> child;
                    for (Id v : lanes)
                        child.push_back(def(v)->args[operand]);
                    int index = word(p, child, scope, false, seen, level + 1);
                    (operand == 0 ? w.left : w.right) = index;
                }
            }
            else
            {
                for (size_t i = 0; i < p.words.size(); ++i)
                    if (p.words[i].kind == Kind::Other && p.words[i].values == lanes)
                        return int(i);
                const bool identical =
                    std::all_of(lanes.begin(), lanes.end(), [&](Id v) { return v == lanes.front(); });
                w.broadcast = identical;
                bool slices = first && first->kind == Kind::Slice && first->args.size() == 1 && first->width == 1 &&
                              plain(*first) && !first->attr.empty();
                int start = slices ? std::stoi(first->attr) : -1;
                slices = slices && start >= 0 && size_t(start) + lanes.size() <= 64;
                for (size_t i = 0; slices && i < lanes.size(); ++i)
                {
                    const auto *r = def(lanes[i]);
                    slices = r && r->kind == Kind::Slice && r->width == 1 && r->args == first->args && plain(*r) &&
                             r->attr == std::to_string(start + int(i)) && sameScope(scope, *r);
                }
                // A scalar source is required for the native shift. For an external
                // source whose width is unknown here, keep ordinary leaf gathers.
                if (slices)
                {
                    const auto *src = def(first->args[0]);
                    slices = src && src->width <= 64 && src->width >= unsigned(start + lanes.size()) &&
                             sameScope(scope, *src);
                }
                unsigned cost = 0;
                if (slices)
                {
                    w.sliceSource = first->args[0];
                    w.sliceStart = start;
                    cost = (start != 0) + 1;
                }
                else if (identical)
                {
                    cost = 1;
                    ++p.broadcastOps;
                }
                else
                {
                    p.gatheredBits += lanes.size();
                    cost = 2u * (lanes.size() - 1); // compile-time constant shifts and ORs
                }
                p.gatherOps += cost;
                p.packedCost += cost;
            }
            p.words.push_back(std::move(w));
            return int(p.words.size() - 1);
        }

        bool accept(std::vector<Id> lanes, const std::vector<const Row *> &sinks, Kind reduction, bool named)
        {
            if (lanes.size() < 2 || lanes.size() > 64)
                return false;
            const Row &scope = *def(lanes.front());
            Pack p;
            p.roots = lanes;
            p.named = named;
            size_t anchor = rows.size();
            for (auto v : lanes)
            {
                const Row &r = *def(v);
                if (!available(r) || !sameScope(scope, r))
                    return false;
                if (sinks.empty())
                    anchor = std::min(anchor, defs.at(v));
            }
            if (!sinks.empty())
            {
                for (auto *s : sinks)
                {
                    if (taken.contains(s->op) || !plain(*s) || !sameScope(scope, *s))
                        return false;
                    p.absorbedSinks.push_back(s->op);
                }
                p.sink = sinks.back()->op;
                p.sinkKind = reduction;
                anchor = defs.at(sinks.back()->value);
            }
            std::unordered_set<Id> seen;
            const int result = word(p, lanes, scope, true, seen, 1);
            if (p.words[result].kind == Kind::Other)
                return false;
            p.anchor = rows[anchor].op;
            // Snapshot boundary: moving reads within a pure epoch is allowed only
            // for already available values. A physical writer or special owner at
            // the boundary needs an independent lifetime proof.
            if (sinks.empty())
            {
                size_t required = rows.size(), ready = anchor;
                for (Id v : lanes)
                {
                    if (def(v)->flags & Stored)
                        required = std::min(required, defs.at(v));
                    if (auto it = users.find(v); it != users.end())
                        for (size_t user : it->second)
                            required = std::min(required, user);
                }
                for (const auto &w : p.words)
                    if (w.kind == Kind::Other)
                        for (Id v : w.values)
                            if (defs.contains(v))
                                ready = std::max(ready, defs.at(v) + 1);
                while (ready < rows.size() && !sameScope(scope, rows[ready]))
                    ++ready;
                if (ready >= rows.size() || ready > required)
                {
                    ++plan.counters["snapshot_rejected_trials"];
                    return false;
                }
                anchor = ready;
                p.anchor = rows[anchor].op;
            }
            for (const auto &w : p.words)
            {
                if (w.kind != Kind::Other)
                    continue;
                for (Id v : w.values)
                {
                    const auto *r = def(v);
                    if (!r)
                        continue;
                    if (seen.contains(v) || defs.at(v) >= anchor || (r->flags & (Alias | Event | Barrier)) ||
                        r->epoch != scope.epoch || (r->arm && r->arm != scope.arm))
                    {
                        ++plan.counters["snapshot_rejected_trials"];
                        return false;
                    }
                }
            }
            if (sinks.empty())
            {
                p.extracts = lanes.size();
                p.packedCost += 2 * lanes.size() - 1;
                if (p.levels < 2)
                    return false;
            }
            else
            {
                // A horizontal AND/OR tree has one scalar operator per internal node.
                // For concat/reduce each original lane must enter the scalar word.
                p.scalarCost += reduction == Kind::And || reduction == Kind::Or ? sinks.size() : lanes.size();
                p.packedCost += reduction == Kind::And || reduction == Kind::ReduceAnd ? 2 : 1;
            }
            if (p.scalarCost <= p.packedCost)
            {
                ++plan.counters["nonpositive_cost_trials"];
                return false;
            }
            for (Id v : seen)
                if (boundaryValues.contains(v))
                    return false;
            for (const auto &w : p.words)
                if (w.kind == Kind::Other)
                    for (auto v : w.values)
                        if (def(v) && taken.contains(def(v)->op))
                            return false;
            for (const auto &w : p.words)
                if (w.kind == Kind::Other)
                    boundaryValues.insert(w.values.begin(), w.values.end());
            for (auto op : p.members)
                taken.insert(op);
            for (auto op : p.absorbedSinks)
                taken.insert(op);
            plan.packs.push_back(std::move(p));
            return true;
        }

        void reduceRoots(size_t pos)
        {
            const auto &root = rows[pos];
            if (!plain(root) || taken.contains(root.op))
                return;
            if (terminal(root.kind) && root.args.size() == 1)
            {
                const auto *concat = def(root.args[0]);
                if (!concat || concat->kind != Kind::Concat || !privateValue(*concat) || concat->args.size() < 2 ||
                    concat->args.size() > 64 || concat->width != concat->args.size())
                    return;
                for (Id v : concat->args)
                    if (!def(v) || !available(*def(v)) || !privateValue(*def(v)))
                        return;
                auto lanes = concat->args;
                std::reverse(lanes.begin(), lanes.end());
                accept(std::move(lanes), {concat, &root}, root.kind, false);
            }
            else if (available(root) && (root.kind == Kind::And || root.kind == Kind::Or))
            {
                // Try each homogeneous frontier of a binary reduction. All removed
                // inner nodes must have exactly one use in this tree.
                std::vector<const Row *> sinks{&root};
                auto lanes = root.args;
                while (lanes.size() <= 64)
                {
                    bool allPrivate = true, expand = false;
                    for (Id v : lanes)
                    {
                        const auto *r = def(v);
                        if (!r || !available(*r) || !privateValue(*r) || !sameScope(root, *r))
                        {
                            allPrivate = false;
                            break;
                        }
                        expand |= r->kind == root.kind;
                    }
                    if (!allPrivate)
                        break;
                    if (accept(lanes, sinks, root.kind, false))
                        return;
                    if (!expand)
                        break;
                    std::vector<Id> next;
                    for (Id v : lanes)
                    {
                        const Row *r = def(v);
                        if (r->kind == root.kind)
                        {
                            sinks.insert(sinks.end() - 1, r);
                            next.insert(next.end(), r->args.begin(), r->args.end());
                        }
                        else
                            next.push_back(v);
                    }
                    lanes = std::move(next);
                }
            }
        }

      public:
        Planner(const std::vector<Row> &r, bool guard) : rows(r), depth(r.size()), guarded(guard)
        {
            for (size_t i = 0; i < rows.size(); ++i)
                if (rows[i].value)
                    defs.emplace(rows[i].value, i);
            for (size_t i = 0; i < rows.size(); ++i)
            {
                for (Id v : rows[i].args)
                {
                    users[v].push_back(i);
                    if (auto it = defs.find(v); it != defs.end() && it->second < i)
                        depth[i] = std::max(depth[i], depth[it->second] + 1);
                }
            }
        }
        Plan run()
        {
            using Key = std::tuple<unsigned, uint64_t, unsigned, Kind>;
            std::map<Key, std::vector<Id>> buckets;
            for (size_t i = 0; i < rows.size(); ++i)
            {
                const auto &r = rows[i];
                if (!bitOp(r))
                    continue;
                ++plan.counters["one_bit"];
                if (guarded)
                {
                    ++plan.counters["unmodeled_guard"];
                    continue;
                }
                if (!plain(r))
                {
                    ++plan.counters["owned_or_protected"];
                    continue;
                }
                buckets[{r.epoch, r.arm, depth[i], r.kind}].push_back(r.value);
            }
            if (!guarded)
                for (size_t i = rows.size(); i--;)
                    reduceRoots(i);
            for (auto it = buckets.rbegin(); it != buckets.rend(); ++it)
            {
                const auto &bucket = it->second;
                if (bucket.size() < 2)
                {
                    ++plan.counters["singleton_scope_depth_kind"];
                    continue;
                }
                plan.counters["scope_depth_peers"] += bucket.size();
                // Prefer same local definition and source across distinct hierarchy
                // paths. Anonymous values then use the verified local operator tree.
                std::map<std::pair<std::string, std::string>, std::vector<Id>> byName;
                for (Id v : bucket)
                {
                    const auto &r = *def(v);
                    auto last = r.symbol.rfind('$');
                    if (last != std::string::npos && !r.source.empty())
                        byName[{r.source, r.symbol.substr(last + 1)}].push_back(v);
                }
                auto tryRanges = [&](const std::vector<Id> &values, bool named)
                {
                    std::vector<Id> availableRoots;
                    for (Id v : values)
                        if (!taken.contains(def(v)->op))
                            availableRoots.push_back(v);
                    auto attempt = [&](auto &self, size_t from, size_t to) -> void
                    {
                        if (to - from < 2)
                            return;
                        std::vector<Id> range(availableRoots.begin() + from, availableRoots.begin() + to);
                        if (accept(std::move(range), {}, Kind::Other, named) || to - from == 2)
                            return;
                        size_t mid = from + (to - from) / 2;
                        self(self, from, mid);
                        self(self, mid, to);
                    };
                    for (size_t i = 0; i < availableRoots.size(); i += 64)
                        attempt(attempt, i, std::min(i + 64, availableRoots.size()));
                };
                for (const auto &[key, vals] : byName)
                    if (vals.size() > 1)
                        tryRanges(vals, true);
                // Matching immediate operand shapes prevents unrelated scalar roots
                // from obscuring lanes of the same expression in a large bucket.
                std::map<std::vector<Kind>, std::vector<Id>> shapes;
                for (Id v : bucket)
                {
                    std::vector<Kind> shape;
                    for (Id a : def(v)->args)
                    {
                        const auto *r = def(a);
                        shape.push_back(r ? r->kind : Kind::Other);
                    }
                    shapes[shape].push_back(v);
                }
                for (const auto &[shape, vals] : shapes)
                    tryRanges(vals, false);
            }
            return std::move(plan);
        }
    };
} // namespace wolvrix::lib::emit::bool_lanes
