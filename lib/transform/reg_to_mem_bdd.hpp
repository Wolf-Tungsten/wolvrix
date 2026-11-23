#pragma once

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <vector>

namespace wolvrix::lib::transform::detail
{
    // A per-candidate reduced ordered BDD. Exceeding either budget declines the
    // transformation before any new GRH operations have been created.
    class RowWriteBdd
    {
    public:
        struct Limit {};
        using Id = unsigned;
        struct Node { unsigned var; Id low, high; };
        static constexpr unsigned terminal = std::numeric_limits<unsigned>::max();

        Id make(unsigned var, Id low, Id high)
        {
            if (low == high) return low;
            const std::array key{var, low, high};
            auto [it, inserted] = unique_.try_emplace(key, nodes_.size());
            if (inserted) {
                if (nodes_.size() >= 32768) throw Limit{};
                nodes_.push_back({var, low, high});
            }
            return it->second;
        }

        Node node(Id id) const { return nodes_[id]; }

        Id select(Id cond, Id yes, Id no)
        {
            if (cond == 1 || yes == no) return yes;
            if (cond == 0) return no;
            if (yes == 1 && no == 0) return cond;
            const std::array key{cond, yes, no};
            if (auto it = choices_.find(key); it != choices_.end()) return it->second;
            const unsigned var = std::min({node(cond).var, node(yes).var, node(no).var});
            auto branch = [&](Id id, bool high) {
                const Node n = node(id);
                return n.var == var ? (high ? n.high : n.low) : id;
            };
            const Id low = select(branch(cond, false), branch(yes, false), branch(no, false));
            const Id high = select(branch(cond, true), branch(yes, true), branch(no, true));
            const Id result = make(var, low, high);
            if (choices_.size() >= 131072) throw Limit{};
            choices_.emplace(key, result);
            return result;
        }
        Id both(Id a, Id b) { return select(a, b, 0); }
        Id either(Id a, Id b) { return select(a, 1, b); }
        Id negate(Id a) { return select(a, 0, 1); }

    private:
        std::vector<Node> nodes_{{terminal, 0, 0}, {terminal, 1, 1}};
        std::map<std::array<unsigned, 3>, Id> unique_, choices_;
    };
}
