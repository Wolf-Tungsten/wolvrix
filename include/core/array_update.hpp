#ifndef WOLVRIX_ARRAY_UPDATE_HPP
#define WOLVRIX_ARRAY_UPDATE_HPP

#include "core/grh.hpp"

#include <iterator>

namespace slang { class SVInt; }

namespace wolvrix::lib::grh {

struct ArrayUpdateEntry {
    ValueId enable;
    std::span<const ValueId> indices;
    ValueId data;
};

// Borrowed spans remain valid only until the graph's operands/attrs are changed.
// Layout is checked once; traversal never rescans preceding groups.
class ArrayUpdateView {
public:
    class Iterator {
    public:
        using value_type = ArrayUpdateEntry;
        using difference_type = std::ptrdiff_t;
        using iterator_category = std::input_iterator_tag;

        ArrayUpdateEntry operator*() const;
        Iterator& operator++();
        void operator++(int) { ++*this; }
        bool operator==(const Iterator& other) const { return group_ == other.group_; }

    private:
        friend class ArrayUpdateView;
        Iterator(const ArrayUpdateView* view, std::size_t group, std::size_t offset)
            : view_(view), group_(group), offset_(offset) {}
        const ArrayUpdateView* view_;
        std::size_t group_;
        std::size_t offset_;
    };

    ArrayUpdateView(const Graph& graph, OperationId operation);
    ValueId base() const { return operands_.front(); }
    std::size_t size() const { return counts_.size(); }
    Iterator begin() const { return Iterator(this, 0, 1); }
    Iterator end() const { return Iterator(this, counts_.size(), operands_.size()); }

private:
    std::span<const ValueId> operands_;
    std::span<const int64_t> counts_;
};

// Returns a diagnostic for malformed layout or a full type contract violation.
std::string verifyArrayUpdate(const Graph& graph, OperationId operation);

// Compiler/reference evaluation, not a generated simulator runtime helper.
// Values follow the operation's complete operand order and exact bit widths.
slang::SVInt evaluateArrayUpdate(const Graph& graph, OperationId operation,
                               std::span<const slang::SVInt> values);

} // namespace wolvrix::lib::grh

#endif
