#ifndef WOLVRIX_EMIT_GRHSIM_EMIT_GUARDED_RUNTIME_TEXT_HPP
#define WOLVRIX_EMIT_GRHSIM_EMIT_GUARDED_RUNTIME_TEXT_HPP

#include <string_view>

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view guardedRuntime = R"GRHSIM(
#include <cstring>
#include <deque>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace grh_runtime {

struct UnknownWrite {};

// The two partitions can visit independent effects in different orders.
// Keep an invocation count and the returned bytes per original RTL site.
struct Replay {
    struct Site {
        std::size_t pending = 0;
        std::size_t offset = 0;
        std::vector<unsigned char> data;
    };
    enum class Mode { Record, Restore, Interrupted, Live };
    Mode mode = Mode::Record;
    std::vector<Site> sites;
    std::size_t bytes = 0;

    template<class... T> bool consume(std::size_t id, T&... outputs) {
        if (mode == Mode::Live) return false;
        if (mode == Mode::Record) {
            if (id >= sites.size()) sites.resize(id + 1);
            ++sites[id].pending;
            return false;
        }
        if (id >= sites.size() || !sites[id].pending) {
            if (mode == Mode::Interrupted) return false;
            throw std::runtime_error("GRHSIM replay encountered an unrecorded effect");
        }
        auto& site = sites[id];
        --site.pending;
        if constexpr (sizeof...(outputs)) {
            if (site.data.size() - site.offset < (sizeof(T) + ...))
                throw std::runtime_error("GRHSIM replay DPI payload mismatch");
            ((std::memcpy(&outputs, site.data.data() + site.offset, sizeof(T)), site.offset += sizeof(T)), ...);
        }
        return true;
    }
    template<class... T> void save(std::size_t id, const T&... outputs) {
        static_assert((std::is_trivially_copyable_v<T> && ...));
        if (mode != Mode::Record) return;
        auto& data = sites[id].data;
        auto cursor = data.size();
        data.resize(cursor + (sizeof(T) + ...));
        ((std::memcpy(data.data() + cursor, &outputs, sizeof(T)), cursor += sizeof(T)), ...);
        bytes += (sizeof(T) + ...);
    }
    void finish() {
        for (const auto& site : sites)
            if (site.pending || site.offset != site.data.size())
                throw std::runtime_error("GRHSIM replay left unmatched effects");
        *this = {};
        mode = Mode::Live;
    }
};

template<class T> bool hasMask(const T& value) {
    if constexpr (requires { value.begin(); }) {
        for (const auto& item : value)
            if (hasMask(item)) return true;
        return false;
    } else return value != 0;
}

} // namespace grh_runtime
)GRHSIM";

} // namespace wolvrix::lib::transform::emit

#endif
