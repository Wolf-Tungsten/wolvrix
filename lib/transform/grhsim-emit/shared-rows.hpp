#ifndef WOLVRIX_TRANSFORM_GRHSIM_EMIT_SHARED_ROWS_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_EMIT_SHARED_ROWS_HPP

#include "transform/grhsim-emit/skeleton.hpp"

#include <charconv>
#include <span>
#include <string_view>

namespace wolvrix::lib::transform::emit::skeleton_detail {

struct ByteLine {
    std::string_view rest;

    bool take(std::string_view prefix)
    {
        if (!rest.starts_with(prefix)) return false;
        rest.remove_prefix(prefix.size());
        return true;
    }

    bool number(std::size_t& value)
    {
        if (rest.empty()) return false;
        // The emitter spells indices in decimal. C++ would interpret a
        // leading zero as octal, and a padded identifier is a different name.
        if (rest.size() > 1 && rest[0] == '0' && rest[1] >= '0' && rest[1] <= '9') return false;
        const auto parsed = std::from_chars(rest.data(), rest.data() + rest.size(), value);
        if (parsed.ec != std::errc{}) return false;
        rest.remove_prefix(parsed.ptr - rest.data());
        return true;
    }

    bool local(std::size_t& value) { return take("grh_l_") && number(value); }

    std::string_view line()
    {
        const auto end = rest.find('\n');
        const auto result = rest.substr(0, end);
        rest.remove_prefix(end == rest.npos ? rest.size() : end + 1);
        return result;
    }
};

struct RowField {
    std::size_t column;
    std::uint64_t minimum, maximum;
};

// A miss executes the private calculation. Both paths execute the original
// comparisons, writes and notifications with the current row's parameters.
bool cacheByteRow(Skeleton& model, std::string& row, std::span<const RowField> fields,
                  std::size_t group, std::size_t& budget);
void packByteStores(const Skeleton& model, std::string& row, std::span<const RowField> fields);
std::size_t bytePoolSize(const Skeleton& model, std::string_view pool);
bool byteAccess(std::string_view suffix, std::string_view afterIndex);

} // namespace wolvrix::lib::transform::emit::skeleton_detail

#endif
