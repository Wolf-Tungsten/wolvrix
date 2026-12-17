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

public:
    Waveform(const char* path, const char* top)
        : writer_(fstWriterCreate(path ? path : "wave.fst", 1))
    {
        if (!writer_) throw std::runtime_error("Cannot open GRHSIM FST waveform");
        fstWriterSetPackType(writer_, FST_WR_PT_LZ4);
        fstWriterSetFileType(writer_, FST_FT_VERILOG);
        fstWriterSetTimescale(writer_, -9);
        fstWriterSetVersion(writer_, "wolvrix grhsim");
        fstWriterSetScope(writer_, FST_ST_VCD_MODULE, top, nullptr);
    }
    Waveform(const Waveform&) = delete;
    Waveform& operator=(const Waveform&) = delete;
    ~Waveform()
    {
        if (first_) fstWriterSetUpscope(writer_);
        fstWriterClose(writer_);
    }

    template<class T>
    void add(const T& cell, const char* name, std::uint32_t width)
    {
        if constexpr (requires { std::tuple_size<T>::value; }) {
            for (std::size_t i = 0; i < cell.size(); ++i) {
                auto element = std::string(name) + "[" + std::to_string(i) + "]";
                add(cell[i], element.c_str(), width);
            }
        } else {
            constexpr auto kind = std::is_same_v<T, double> ? FST_VT_VCD_REAL :
                                  std::is_same_v<T, std::string> ? FST_VT_GEN_STRING : FST_VT_SV_LOGIC;
            if constexpr (std::is_same_v<T, double>) width = 64;
            const auto handle = fstWriterCreateVar(writer_, kind, FST_VD_IMPLICIT, width, name, 0);
            if (!handle) throw std::runtime_error("Cannot declare GRHSIM FST signal");
            const auto index = std::is_same_v<T, std::string> ? strings_.size() : words_.size();
            if constexpr (std::is_same_v<T, std::string>) {
                strings_.emplace_back();
            } else {
                // libfst also reads the partial high word when width is a multiple of 64.
                words_.resize(index + 1 + width / 64);
            }
            signals_.push_back({&cell, &sample<T>, index, width, handle});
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
            wave.add(static_cast<const T*>(base)[field.slot], field.name, field.width);
        }};
    }

    void addStates(const Pool* pools, std::span<const DumpField> fields)
    {
        fstWriterSetScope(writer_, FST_ST_VCD_MODULE, "state", nullptr);
        for (const auto& field : fields) {
            const auto& source = pools[field.pool];
            source.bind(*this, source.base, field);
        }
        fstWriterSetUpscope(writer_);
    }

    void dump(std::uint64_t time)
    {
        if (!first_ && time < time_) throw std::invalid_argument("GRHSIM FST time moved backwards");
        // libfst flushes the hierarchy before the first timestamp and later
        // compresses it via mmap. Finish all scopes before that flush.
        if (first_) fstWriterSetUpscope(writer_);
        if (first_ || time != time_) fstWriterEmitTimeChange(writer_, time);
        for (const auto& signal : signals_) signal.sample(*this, signal);
        first_ = false;
        time_ = time;
        if (fstWriterGetFseekFailed(writer_)) throw std::runtime_error("GRHSIM FST write failed");
    }
};

} // namespace grh_runtime
#endif
)GRHSIM";

} // namespace wolvrix::lib::transform::emit

#endif
