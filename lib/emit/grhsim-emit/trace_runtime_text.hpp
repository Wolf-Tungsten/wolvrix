#ifndef WOLVRIX_EMIT_GRHSIM_EMIT_TRACE_RUNTIME_TEXT_HPP
#define WOLVRIX_EMIT_GRHSIM_EMIT_TRACE_RUNTIME_TEXT_HPP

#include <string_view>

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view traceBindingHeader = R"GRHSIM(
namespace grh_runtime {
inline std::size_t traceIndex(const char*& cursor)
{
    std::size_t value = 0;
    for (unsigned shift = 0; ; shift += 7) {
        const auto byte = static_cast<unsigned char>(*cursor++);
        value |= static_cast<std::size_t>(byte & 127U) << shift;
        if (!(byte & 128U)) return value;
    }
}

class TraceBindings {
    struct Pool {
        const void* base;
        fstHandle (*bind)(Waveform&, const void*, std::size_t, const char*, std::uint32_t, fstHandle, fstVarDir);
    };
    Waveform& wave;
    std::vector<Pool> pools;
    std::vector<fstHandle> handles;
    std::size_t depth = 0;

public:
    explicit TraceBindings(Waveform& target) : wave(target) {}

    template<class T>
    void pool(const T* cells)
    {
        pools.push_back({cells, [](Waveform& target, const void* base, std::size_t slot,
                                   const char* name, std::uint32_t width, fstHandle alias, fstVarDir direction) {
            const auto& cell = static_cast<const T*>(base)[slot];
            return alias ? target.alias(cell, name, width, alias, direction) :
                           target.add(cell, name, width, base, direction);
        }});
    }

    void bind(const char* cursor, std::size_t bytes)
    {
        const auto* end = cursor + bytes;
        while (cursor < end) {
            const auto tag = traceIndex(cursor);
            if (tag == 0) {
                wave.leaveScope();
                --depth;
                continue;
            }
            if (tag == 1) {
                const auto* name = cursor;
                cursor += std::strlen(cursor) + 1;
                wave.enterScope(name, cursor, depth++ == 0);
            } else {
                const auto& source = pools[tag - 2];
                const auto slot = traceIndex(cursor);
                const auto width = static_cast<std::uint32_t>(traceIndex(cursor));
                const auto binding = traceIndex(cursor);
                const auto alias = binding >> 2;
                const auto handle = source.bind(wave, source.base, slot, cursor, width,
                                                alias ? handles[alias - 1] : 0, static_cast<fstVarDir>(binding & 3));
                if (!alias) handles.push_back(handle);
            }
            cursor += std::strlen(cursor) + 1;
        }
    }
};
}
)GRHSIM";

inline constexpr std::string_view traceRuntimeHeader = R"GRHSIM(
namespace grh_runtime {
class TraceSchedule {
    struct Pool {
        const unsigned char* data;
        std::size_t stride;
    };
    struct Range {
        const unsigned char* data;
        std::size_t stride;
        std::size_t first, end;
    };
    struct Row {
        std::size_t first, offset;
    };
    std::vector<Pool> pools;
    std::vector<Range> ranges;
    std::vector<Row> rows;
    std::vector<std::uint32_t> targets;
    std::vector<std::size_t> starts;
    std::vector<unsigned char> previous, required;
    std::size_t bytes = 0;

public:
    struct Edge {
        std::uint32_t producer, pool, slot, consumer;
    };
    std::vector<unsigned char> active;

    void reset(std::size_t blocks)
    {
        *this = TraceSchedule{};
        required.resize((blocks + 7) / 8);
    }

    template<class T>
    void pool(const T& values)
    {
        pools.push_back({reinterpret_cast<const unsigned char*>(std::data(values)), sizeof(values[0])});
    }

    void require(std::size_t block)
    {
        required[block / 8] |= 1u << (block % 8);
    }

    template<std::size_t count>
    void bind(const char* cursor)
    {
        Edge edges[count];
        for (std::size_t index = 0; index < count; ++index) {
            auto& edge = edges[index];
            edge.producer = static_cast<std::uint32_t>(traceIndex(cursor));
            edge.pool = static_cast<std::uint32_t>(traceIndex(cursor));
            edge.slot = static_cast<std::uint32_t>(traceIndex(cursor));
            edge.consumer = static_cast<std::uint32_t>(traceIndex(cursor));
        }
        for (std::size_t index = 0; index < count;) {
            const auto& edge = edges[index];
            const auto& source = pools[edge.pool];
            while (rows.size() <= edge.producer) rows.push_back({ranges.size(), bytes});
            const auto* data = source.data + source.stride * edge.slot;
            const auto first = starts.size();
            auto slot = edge.slot;
            do {
                starts.push_back(targets.size());
                do {
                    targets.push_back(edges[index++].consumer);
                } while (index < count && edges[index].producer == edge.producer &&
                         edges[index].pool == edge.pool && edges[index].slot == slot);
                ++slot;
                bytes += source.stride;
            } while (index < count && edges[index].producer == edge.producer &&
                     edges[index].pool == edge.pool && edges[index].slot == slot &&
                     (slot - edge.slot) * source.stride < 256);
            ranges.push_back({data, source.stride, first, starts.size()});
        }
    }

    void finish(std::size_t blocks)
    {
        rows.resize(blocks + 2, Row{ranges.size(), bytes});
        starts.push_back(targets.size());
        previous.resize(bytes);
    }

    void publish(std::size_t producer)
    {
        auto offset = rows[producer].offset;
        for (auto index = rows[producer].first; index < rows[producer + 1].first; ++index) {
            const auto& range = ranges[index];
            const auto size = (range.end - range.first) * range.stride;
            auto* last = previous.data() + offset;
            offset += size;
            if (!std::memcmp(last, range.data, size)) continue;
            for (auto cell = range.first; cell < range.end; ++cell) {
                const auto pos = (cell - range.first) * range.stride;
                if (range.end - range.first > 1 && !std::memcmp(last + pos, range.data + pos, range.stride)) continue;
                for (auto target = starts[cell]; target < starts[cell + 1]; ++target) {
                    const auto block = targets[target];
                    active[block / 8] |= 1u << (block % 8);
                }
            }
            std::memcpy(last, range.data, size);
        }
    }

    void begin(bool reuse)
    {
        if (reuse) active = required;
        else active.assign(required.size(), 255);
        publish(0);
    }
};
}
)GRHSIM";

}

#endif
