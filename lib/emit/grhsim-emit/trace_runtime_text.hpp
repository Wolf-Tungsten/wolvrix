#ifndef WOLVRIX_EMIT_GRHSIM_EMIT_TRACE_RUNTIME_TEXT_HPP
#define WOLVRIX_EMIT_GRHSIM_EMIT_TRACE_RUNTIME_TEXT_HPP

#include <string_view>

namespace wolvrix::lib::transform::emit {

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

    void bind(const Edge* edges, std::size_t count)
    {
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
