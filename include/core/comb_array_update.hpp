#ifndef WOLVRIX_COMB_ARRAY_UPDATE_HPP
#define WOLVRIX_COMB_ARRAY_UPDATE_HPP

#include "core/grh.hpp"

#include <iterator>

namespace slang { class SVInt; }

namespace wolvrix::lib::grh {

struct CombArrayUpdateEntry {
    ValueId enable;
    std::span<const ValueId> indices;
    ValueId data;
};

// Borrowed spans remain valid only until the graph's operands/attrs are changed.
// Layout is checked once; traversal never rescans preceding groups.
class CombArrayUpdateView {
public:
    class Iterator {
    public:
        using value_type = CombArrayUpdateEntry;
        using difference_type = std::ptrdiff_t;
        using iterator_category = std::input_iterator_tag;

        CombArrayUpdateEntry operator*() const;
        Iterator& operator++();
        void operator++(int) { ++*this; }
        bool operator==(const Iterator& other) const { return group_ == other.group_; }

    private:
        friend class CombArrayUpdateView;
        Iterator(const CombArrayUpdateView* view, std::size_t group, std::size_t offset)
            : view_(view), group_(group), offset_(offset) {}
        const CombArrayUpdateView* view_;
        std::size_t group_;
        std::size_t offset_;
    };

    CombArrayUpdateView(const Graph& graph, OperationId operation);
    ValueId base() const { return operands_.front(); }
    std::size_t size() const { return counts_.size(); }
    Iterator begin() const { return Iterator(this, 0, 1); }
    Iterator end() const { return Iterator(this, counts_.size(), operands_.size()); }

private:
    std::span<const ValueId> operands_;
    std::span<const int64_t> counts_;
};

// Returns a diagnostic for malformed layout or a full type contract violation.
std::string verifyCombArrayUpdate(const Graph& graph, OperationId operation);

// Compiler/reference evaluation, not a generated simulator runtime helper.
// Values follow the operation's complete operand order and exact bit widths.
slang::SVInt evaluateCombArrayUpdate(const Graph& graph, OperationId operation,
                               std::span<const slang::SVInt> values);

} // namespace wolvrix::lib::grh

#endif
