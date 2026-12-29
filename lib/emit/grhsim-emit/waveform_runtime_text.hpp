#ifndef WOLVRIX_EMIT_GRHSIM_EMIT_WAVEFORM_RUNTIME_TEXT_HPP
#define WOLVRIX_EMIT_GRHSIM_EMIT_WAVEFORM_RUNTIME_TEXT_HPP

#include <string_view>

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view waveformRuntimeHeader = R"GRHSIM(
#ifndef WOLVRIX_GRHSIM_GENERATED_WAVEFORM_HPP
#define WOLVRIX_GRHSIM_GENERATED_WAVEFORM_HPP

#include "fstapi.h"
#include <tuple>

namespace grh_runtime {

// Bind ports and persistent state at open. Only an explicit dump reads the model.
class Waveform {
    // Scan only pointers and previous values in the common unchanged case.
    // Keep FST metadata cold and avoid an indirect call per scalar per edge.
    template<class T>
    struct Scalars {
        struct Field {
            std::uint32_t width;
            fstHandle handle;
        };
        std::vector<const T*> cells;
        std::vector<T> previous;
        std::vector<Field> fields;
        struct Range {
            std::size_t start, end;
        };
        std::vector<Range> ranges;
        const void* lastPool;
        std::size_t start;
        static constexpr std::size_t block = 64 / sizeof(T);

        // Keep tuple default construction valid while Waveform is incomplete.
        Scalars() : lastPool(nullptr), start(0) {}

        // Only coalesce cells known to belong to the same generated array.
        // Aliases, holes and arbitrary ports still use the individual pointers.
        void add(const T& cell, std::uint32_t width, fstHandle handle, const void* pool)
        {
            if (!pool || pool != lastPool || cells.back() + 1 != &cell) start = cells.size();
            lastPool = pool;
            cells.push_back(&cell);
            previous.push_back(0);
            fields.push_back({width, handle});
            if (cells.size() - start == block) ranges.push_back({start, cells.size()});
            else if (cells.size() - start > block) ranges.back().end = cells.size();
        }

        void dump(fstWriterContext* writer, bool first)
        {
            const auto sampleCell = [&](std::size_t i, T value) {
                const T prior = previous[i];
                if (!first && prior == value) return;
                previous[i] = value;
                const auto [width, handle] = fields[i];
                const auto mask = wordMask(width);
                if (first || ((prior ^ value) & mask))
                    fstWriterEmitValueChange64(writer, handle, width, value & mask);
            };
            std::size_t i = 0;
            for (const auto& range : ranges) {
                for (; i < range.start; ++i) sampleCell(i, *cells[i]);
                for (; i + block <= range.end; i += block) {
                    const auto* source = cells[i];
                    if (!first && std::memcmp(source, previous.data() + i, 64) == 0) continue;
                    constexpr auto lanes = 8 / sizeof(T);
                    for (std::size_t j = 0; j < block; j += lanes) {
                        if constexpr (lanes > 1)
                            if (!first && std::memcmp(source + j, previous.data() + i + j, 8) == 0) continue;
                        for (std::size_t k = j; k < j + lanes; ++k) sampleCell(i + k, source[k]);
                    }
                }
            }
            for (; i < cells.size(); ++i) sampleCell(i, *cells[i]);
        }
    };
    std::tuple<Scalars<std::uint8_t>, Scalars<std::uint16_t>,
               Scalars<std::uint32_t>, Scalars<std::uint64_t>> scalars_;

    struct Signal {
        const void* cell;
        void (*sample)(Waveform&, const Signal&);
        std::size_t offset;
        std::uint32_t width;
        fstHandle handle;
    };

    fstWriterContext* writer_;
    std::vector<Signal> signals_;
    std::vector<std::uint64_t> words_;
    std::vector<std::string> strings_;
    std::uint64_t time_ = 0;
    bool first_ = true;

    template<class T>
    static void sample(Waveform& wave, const Signal& signal)
    {
        const auto& value = *static_cast<const T*>(signal.cell);
        if constexpr (std::is_same_v<T, std::string>) {
            auto& last = wave.strings_[signal.offset];
            if (!wave.first_ && last == value) return;
            if (value.size() > UINT32_MAX) throw std::length_error("GRHSIM FST string too long");
            last = value;
            fstWriterEmitVariableLengthValueChange(wave.writer_, signal.handle, value.data(),
                                                   static_cast<std::uint32_t>(value.size()));
        } else if constexpr (std::is_same_v<T, double>) {
            auto& last = wave.words_[signal.offset];
            const auto bits = std::bit_cast<std::uint64_t>(value);
            if (!wave.first_ && bits == last) return;
            last = bits;
            fstWriterEmitValueChange(wave.writer_, signal.handle, &value);
        } else {
            auto* last = wave.words_.data() + signal.offset;
            bool changed = wave.first_;
            for (std::size_t bit = 0; bit < signal.width; bit += 64) {
                const auto word = getWord(value, signal.width, bit);
                changed |= last[bit / 64] != word;
                last[bit / 64] = word;
            }
            if (changed)
                fstWriterEmitValueChangeVec64(wave.writer_, signal.handle, signal.width, last);
        }
    }

    template<class T, std::size_t Size>
    static void sampleMemory(Waveform& wave, const Signal& signal)
    {
        const auto* cells = static_cast<const T*>(signal.cell);
        constexpr auto stride = sizeof(T) / sizeof(std::uint64_t);
        constexpr auto block = std::max<std::size_t>(1, 256 / sizeof(T));
        for (std::size_t i = 0; i < Size; i += block) {
            const auto end = std::min(i + block, Size);
            const auto* last = wave.words_.data() + signal.offset + i * stride;
            if (!wave.first_ && std::memcmp(cells + i, last, (end - i) * sizeof(T)) == 0) continue;
            for (auto j = i; j < end; ++j)
                sample<T>(wave, {cells + j, nullptr, signal.offset + j * stride, signal.width,
                                 static_cast<fstHandle>(signal.handle + j)});
        }
    }

    unsigned scopeDepth_ = 1;
    decltype(WaveformOptions::portName) portName_;
    void closeScopes()
    {
        while (scopeDepth_) {
            fstWriterSetUpscope(writer_);
            --scopeDepth_;
        }
    }

public:
    Waveform(const char* path, const char* top, const WaveformOptions& options)
        : writer_(fstWriterCreate(path ? path : "wave.fst", 1)), portName_(options.portName)
    {
        if (!writer_) throw std::runtime_error("Cannot open GRHSIM FST waveform");
        fstWriterSetPackType(writer_, FST_WR_PT_FASTLZ);
        fstWriterSetFileType(writer_, FST_FT_VERILOG);
        fstWriterSetTimescale(writer_, options.timescale);
        fstWriterSetVersion(writer_, "wolvrix grhsim");
        std::string_view scope = options.scope ? options.scope : top;
        for (auto dot = scope.find('.'); dot != scope.npos; dot = scope.find('.')) {
            fstWriterSetScope(writer_, FST_ST_VCD_MODULE, std::string(scope.substr(0, dot)).c_str(), nullptr);
            ++scopeDepth_;
            scope.remove_prefix(dot + 1);
        }
        fstWriterSetScope(writer_, FST_ST_VCD_MODULE, scope.data(), top);
    }
    Waveform(const Waveform&) = delete;
    Waveform& operator=(const Waveform&) = delete;
    ~Waveform()
    {
        closeScopes();
        fstWriterClose(writer_);
    }

    template<class T>
    fstHandle add(const T& cell, const char* name, std::uint32_t width, const void* pool = nullptr,
                  fstVarDir direction = FST_VD_IMPLICIT)
    {
        if (portName_ && direction != FST_VD_IMPLICIT && !pool) name = portName_(name);
        if constexpr (requires { std::tuple_size<T>::value; }) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            using Element = typename T::value_type;
            constexpr auto size = std::tuple_size_v<T>;
            if constexpr (size >= 16 && sizeof(Element) > 8 && sizeof(Element) % 8 == 0 &&
                          std::is_trivially_copyable_v<Element> && !requires (Element v) { v.data(); }) {
                if (width > 64 && width <= sizeof(Element) * 8) {
                    fstHandle first = 0;
                    for (std::size_t i = 0; i < size; ++i) {
                        auto element = std::string(name) + "[" + std::to_string(i) + "]";
                        const auto handle = fstWriterCreateVar(writer_, FST_VT_SV_LOGIC, direction,
                                                               width, element.c_str(), 0);
                        if (!i) first = handle;
                        if (!handle || handle != first + i) throw std::runtime_error("Invalid FST memory handles");
                    }
                    const auto offset = words_.size();
                    // libfst may read one extra word for an exact multiple of 64 bits.
                    words_.resize(offset + size * (sizeof(Element) / 8) + 1);
                    signals_.push_back({cell.data(), &sampleMemory<Element, size>, offset, width, first});
                    return first;
                }
            }
#endif
            fstHandle first = 0;
            for (std::size_t i = 0; i < cell.size(); ++i) {
                auto element = std::string(name) + "[" + std::to_string(i) + "]";
                const auto handle = add(cell[i], element.c_str(), width, cell.data(), direction);
                if (!i) first = handle;
            }
            return first;
        } else {
            constexpr auto kind = std::is_same_v<T, double> ? FST_VT_VCD_REAL :
                                  std::is_same_v<T, std::string> ? FST_VT_GEN_STRING : FST_VT_SV_LOGIC;
            if constexpr (std::is_same_v<T, double>) width = 64;
            const auto handle = fstWriterCreateVar(writer_, kind, direction, width, name, 0);
            if (!handle) throw std::runtime_error("Cannot declare GRHSIM FST signal");
            if constexpr (std::is_same_v<T, std::uint8_t> || std::is_same_v<T, std::uint16_t> ||
                          std::is_same_v<T, std::uint32_t> || std::is_same_v<T, std::uint64_t>) {
                if (width <= 64) {
                    std::get<Scalars<T>>(scalars_).add(cell, width, handle, pool);
                    return handle;
                }
            }
            const auto index = std::is_same_v<T, std::string> ? strings_.size() : words_.size();
            if constexpr (std::is_same_v<T, std::string>) {
                strings_.emplace_back();
            } else {
                // libfst also reads the partial high word when width is a multiple of 64.
                words_.resize(index + 1 + width / 64);
            }
            signals_.push_back({&cell, &sample<T>, index, width, handle});
            return handle;
        }
    }

    struct Pool {
        const void* base;
        void (*bind)(Waveform&, const void*, const DumpField&);
    };

    template<class T, std::size_t Size>
    static Pool pool(const std::array<T, Size>& cells)
    {
        return {cells.data(), [](Waveform& wave, const void* base, const DumpField& field) {
            wave.add(static_cast<const T*>(base)[field.slot], field.name, field.width, base);
        }};
    }

    void addStates(const Pool* pools, DumpCursor& fields, const char* instances)
    {
        struct Scope {
            const char* module = nullptr;
            Scope* parent = nullptr;
            bool visible = false;
            std::map<std::string, Scope> children;
            std::vector<std::pair<std::string, DumpField>> entries;
        };
        Scope root;
        std::map<std::string_view, Scope*> lookup;
        const auto read = [&] {
            const auto* text = instances;
            instances += std::strlen(text) + 1;
            return text;
        };
        while (*instances) {
            const auto* key = read();
            std::string_view path(read());
            auto* scope = &root;
            while (!path.empty()) {
                const auto dot = path.find('.');
                auto& child = scope->children[std::string(path.substr(0, dot))];
                child.parent = scope;
                scope = &child;
                if (dot == path.npos) break;
                path.remove_prefix(dot + 1);
            }
            scope->module = read();
            lookup.emplace(key, scope);
        }
        DumpField field;
        while (fields.next(field)) {
            if (field.hidden) continue;
            auto* scope = &root;
            std::string_view name(field.name);
            for (auto pos = name.rfind('$'); pos != name.npos; pos = pos ? name.rfind('$', pos - 1) : name.npos) {
                auto found = lookup.find(name.substr(0, pos));
                if (found == lookup.end()) continue;
                scope = found->second;
                name.remove_prefix(pos + 1);
                break;
            }
            auto& [leaf, entry] = scope->entries.emplace_back(std::string(name), field);
            entry.name = nullptr;
            for (auto pos = leaf.find("__DOT__"); pos != leaf.npos; pos = leaf.find("__DOT__", pos + 1))
                leaf.replace(pos, 7, ".");
            for (; scope && !scope->visible; scope = scope->parent) scope->visible = true;
        }
        const auto visit = [&](auto&& self, Scope& scope, const char* name) -> void {
            const auto kind = scope.parent && (!scope.module || !*scope.module) ? FST_ST_VCD_GENERATE : FST_ST_VCD_MODULE;
            fstWriterSetScope(writer_, kind, name, scope.module);
            for (auto& [leaf, entry] : scope.entries) {
                entry.name = leaf.c_str();
                const auto& source = pools[entry.pool];
                source.bind(*this, source.base, entry);
            }
            for (auto& [childName, child] : scope.children)
                if (child.visible) self(self, child, childName.c_str());
            fstWriterSetUpscope(writer_);
        };
        visit(visit, root, "state");
    }

    void dump(std::uint64_t time)
    {
        if (!first_ && time < time_) throw std::invalid_argument("GRHSIM FST time moved backwards");
        // libfst flushes the hierarchy before the first timestamp and later
        // compresses it via mmap. Finish all scopes before that flush.
        if (first_) closeScopes();
        if (first_ || time != time_) fstWriterEmitTimeChange(writer_, time);
        std::apply([&](auto&... batch) { (batch.dump(writer_, first_), ...); }, scalars_);
        for (const auto& signal : signals_) signal.sample(*this, signal);
        first_ = false;
        time_ = time;
        if (fstWriterGetFseekFailed(writer_)) throw std::runtime_error("GRHSIM FST write failed");
    }
};

} // namespace grh_runtime
#endif
)GRHSIM";

inline constexpr std::string_view waveformNetMethods = R"GRHSIM(
    template<class T>
    fstHandle alias(const T& cell, const char* name, std::uint32_t width, fstHandle handle, fstVarDir direction)
    {
        if constexpr (requires { std::tuple_size<T>::value; }) {
            for (std::size_t index = 0; index < cell.size(); ++index) {
                auto element = std::string(name) + "[" + std::to_string(index) + "]";
                handle = alias(cell[index], element.c_str(), width, handle, direction);
            }
            return handle;
        } else {
            if (!handle || fstWriterCreateVar(writer_, FST_VT_SV_LOGIC, direction, width, name, handle) != handle)
                throw std::runtime_error("Invalid GRHSIM FST alias");
            return handle + 1;
        }
    }

    void enterScope(const char* name, const char* module, bool root)
    {
        fstWriterSetScope(writer_, root || *module ? FST_ST_VCD_MODULE : FST_ST_VCD_GENERATE, name, module);
    }
    void leaveScope() { fstWriterSetUpscope(writer_); }

)GRHSIM";

} // namespace wolvrix::lib::transform::emit

#endif
