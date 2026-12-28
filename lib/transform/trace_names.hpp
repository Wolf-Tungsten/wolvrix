#ifndef WOLVRIX_TRANSFORM_TRACE_NAMES_HPP
#define WOLVRIX_TRANSFORM_TRACE_NAMES_HPP

#include <fnmatch.h>
#include <string>
#include <string_view>

namespace wolvrix::lib::transform::trace_names {

inline std::string decode(std::string_view name) {
    constexpr std::string_view separator = "__DOT__";
    std::string result;
    for (auto pos = name.find(separator); pos != name.npos; pos = name.find(separator)) {
        result.append(name.substr(0, pos)).push_back('.');
        name.remove_prefix(pos + separator.size());
    }
    result.append(name);
    return result;
}

inline bool matches(const std::string& pattern, const std::string& path) {
    return pattern == "*" || !fnmatch(pattern.c_str(), path.c_str(), 0);
}

}

#endif
