#pragma once

#include <string_view>

namespace wolvrix::lib::transform::emit {

// Compiled only in Evolution collection models.
inline constexpr std::string_view evolutionRuntimeHeader = R"cpp(
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace grh_evolution {

struct InputDesc {
    const char* name;
    std::uint32_t width;
};

struct StateDesc {
    const char* name;
    std::uint32_t pool;
    std::uint32_t slot;
    std::uint32_t width;
    std::uint32_t leafCount;
    std::uint32_t leafBytes;
    std::uint8_t isArray;
};

struct SliceSink {
    static constexpr std::uint32_t timingWarmup = 128;
    bool sampling = false;
    bool separateTiming = false;
    std::uint64_t length = 0;
    std::uint64_t startEval = 0;
    std::uint32_t blockLength = 64, blockStride = 64;
    virtual ~SliceSink() = default;
    virtual void append(std::uint32_t sequence, std::uint64_t start,
                        std::size_t phases, std::string_view payload) = 0;
    virtual void finish(std::span<const InputDesc> inputs, std::span<const StateDesc> states,
                        std::span<const std::uint8_t> modes, std::span<const std::uint32_t> toggles,
                        std::span<const std::uint32_t> nonzero, std::uint32_t phases,
                        std::uint64_t end) = 0;
    virtual void publish() = 0;
};

class Writer {
public:
    static constexpr std::uint32_t kMaxLeafBytes = 256; // 2048 bits, matching bool-diff maxTrackedBits

    struct LeafDelta {
        std::uint32_t stateIdx = 0;
        std::uint32_t leafIdx = 0;
        std::vector<std::uint8_t> bytes;
    };

    struct PhaseRecord {
        std::uint64_t evalIdx = 0;
        std::vector<std::pair<std::uint32_t, std::uint64_t>> inputs;
        std::vector<LeafDelta> deltas;
    };

    struct BlockRecord {
        std::uint64_t startEval = 0;
        std::vector<LeafDelta> initNz;
        std::vector<PhaseRecord> phases;
    };

    explicit Writer(std::unique_ptr<SliceSink> sink) : sink_(std::move(sink)), active_(bool(sink_))
    {
    }

    bool active() const noexcept { return active_ && !flushed_; }
    std::unique_ptr<SliceSink> takeSlice() noexcept { return std::move(sink_); }

    bool needsPreSnapshot() const noexcept
    {
        if (!active_ || flushed_)
            return false;
        return eval_ == blockStart(nextBlock_) && !inBlock_;
    }

    bool wantsPostSample() const noexcept
    {
        if (!active_ || flushed_)
            return false;
        return inBlock_;
    }

    void initTables(std::span<const InputDesc> inputs, std::span<const StateDesc> states)
    {
        if (initialized_)
            return;
        initialized_ = true;
        inputs_ = inputs;
        states_ = states;
        const std::size_t n = states.size();
        margToggle_.assign(n, 0);
        margNz_.assign(n, 0);
        trackMode_.assign(n, 0); // 0=skip, 1=full leaf bytes, 2=hash-only marginal
        leafOff_.assign(n, 0);
        std::size_t totalBytes = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const auto& st = states[i];
            if (st.leafCount == 0 || st.leafBytes == 0)
                continue;
            const std::uint64_t tot = static_cast<std::uint64_t>(st.leafCount) * st.leafBytes;
            if (!st.isArray || tot <= 4096u) {
                trackMode_[i] = 1;
                leafOff_[i] = totalBytes;
                totalBytes += static_cast<std::size_t>(tot);
            } else if (tot <= 65536u) {
                trackMode_[i] = 2;
            }
        }
        prevBytes_.assign(totalBytes, 0);
        prevHashes_.assign(n, 0);
    }

    template<class VisitLeafFn>
    void beforeEval(std::span<const InputDesc> inputs, std::span<const StateDesc> states,
                    VisitLeafFn&& visitState)
    {
        if (!needsPreSnapshot())
            return;
        initTables(inputs, states);

        // Each window begins with a fresh pre-eval snapshot.
        sink_->sampling = !sink_->separateTiming;
        block_.startEval = eval_;
        block_.phases.reserve(sink_->blockLength);
        inBlock_ = true;

        std::array<std::uint8_t, kMaxLeafBytes> buf{};
        for (std::uint32_t si = 0; si < states_.size(); ++si) {
            const std::uint8_t mode = trackMode_[si];
            if (mode == 0)
                continue;
            const auto& st = states_[si];
            const std::uint32_t lb = std::min<std::uint32_t>(st.leafBytes, kMaxLeafBytes);
            if (mode == 1) {
                const std::size_t base = leafOff_[si];
                visitState(st, [&](std::uint32_t leafIdx, const std::uint8_t* ptr, std::uint32_t bytes) {
                    const std::uint32_t n = std::min<std::uint32_t>(bytes, lb);
                    std::uint8_t* dst = prevBytes_.data() + base + static_cast<std::size_t>(leafIdx) * st.leafBytes;
                    std::memcpy(dst, ptr, n);
                    if (n < st.leafBytes)
                        std::memset(dst + n, 0, st.leafBytes - n);
                    bool nz = false;
                    for (std::uint32_t b = 0; b < n; ++b) {
                        if (ptr[b] != 0) { nz = true; break; }
                    }
                    if (nz) {
                        LeafDelta ld;
                        ld.stateIdx = si;
                        ld.leafIdx = leafIdx;
                        ld.bytes.assign(ptr, ptr + n);
                        block_.initNz.push_back(std::move(ld));
                    }
                });
            } else if (mode == 2) {
                std::uint64_t h = UINT64_C(14695981039346656037);
                visitState(st, [&](std::uint32_t, const std::uint8_t* ptr, std::uint32_t bytes) {
                    const std::uint32_t n = std::min<std::uint32_t>(bytes, lb);
                    for (std::uint32_t b = 0; b < n; ++b) {
                        h ^= ptr[b];
                        h *= UINT64_C(1099511628211);
                    }
                });
                prevHashes_[si] = h;
            }
        }
        (void)buf;
    }

    template<class ReadInputFn, class VisitLeafFn>
    void afterEval(std::span<const InputDesc> inputs, std::span<const StateDesc> states,
                   ReadInputFn&& readInput, VisitLeafFn&& visitState)
    {
        if (!wantsPostSample())
            return;
        initTables(inputs, states);

        if (margPhasesRecorded_ == UINT32_MAX) throw std::overflow_error("Evolution counter overflow");
        ++margPhasesRecorded_;
        auto& phase = block_.phases.emplace_back();
        phase.evalIdx = eval_;
        phase.inputs.reserve(inputs_.size());
        for (std::uint32_t ii = 0; ii < inputs_.size(); ++ii) {
            const std::uint64_t v = readInput(ii);
            if (v != 0)
                phase.inputs.emplace_back(ii, v);
        }

        for (std::uint32_t si = 0; si < states_.size(); ++si) {
            const std::uint8_t mode = trackMode_[si];
            if (mode == 0)
                continue;
            const auto& st = states_[si];
            const std::uint32_t lb = std::min<std::uint32_t>(st.leafBytes, kMaxLeafBytes);
            if (mode == 1) {
                const std::size_t base = leafOff_[si];
                bool anyChanged = false;
                bool anyNz = false;
                visitState(st, [&](std::uint32_t leafIdx, const std::uint8_t* ptr, std::uint32_t bytes) {
                    const std::uint32_t n = std::min<std::uint32_t>(bytes, lb);
                    std::uint8_t* prev = prevBytes_.data() + base + static_cast<std::size_t>(leafIdx) * st.leafBytes;
                    if (std::memcmp(prev, ptr, n) != 0) {
                        anyChanged = true;
                        std::memcpy(prev, ptr, n);
                        LeafDelta ld;
                        ld.stateIdx = si;
                        ld.leafIdx = leafIdx;
                        ld.bytes.assign(ptr, ptr + n);
                        phase.deltas.push_back(std::move(ld));
                    }
                    if (!anyNz) {
                        for (std::uint32_t b = 0; b < n; ++b) {
                            if (ptr[b] != 0) { anyNz = true; break; }
                        }
                    }
                });
                if (anyChanged) ++margToggle_[si];
                if (anyNz) ++margNz_[si];
            } else if (mode == 2) {
                std::uint64_t h = UINT64_C(14695981039346656037);
                bool anyNz = false;
                visitState(st, [&](std::uint32_t, const std::uint8_t* ptr, std::uint32_t bytes) {
                    const std::uint32_t n = std::min<std::uint32_t>(bytes, lb);
                    for (std::uint32_t b = 0; b < n; ++b) {
                        if (ptr[b] != 0) anyNz = true;
                        h ^= ptr[b];
                        h *= UINT64_C(1099511628211);
                    }
                });
                if (h != prevHashes_[si]) {
                    prevHashes_[si] = h;
                    ++margToggle_[si];
                }
                if (anyNz)
                    ++margNz_[si];
            }
        }
    }

    void finishEval()
    {
        if (!active_ || flushed_)
            return;
        if (inBlock_ && block_.phases.size() >= sink_->blockLength) {
            inBlock_ = false;
            drain();
        }
        ++eval_;
        if (sink_->separateTiming && eval_ >= sink_->startEval) {
            // Allow the workers to warm up after walking the state arrays.
            const auto offset = (eval_ - sink_->startEval) % sink_->blockStride;
            sink_->sampling = offset >= sink_->blockLength + SliceSink::timingWarmup;
        }
        if (sink_ && sink_->length && eval_ >= sink_->startEval && eval_ - sink_->startEval >= sink_->length) {
            flush();
            return;
        }
    }

    void flush()
    {
        if (!active_ || flushed_)
            return;
        flushed_ = true;
        sink_->sampling = false;
        if (!margPhasesRecorded_)
            return;

        if (!block_.phases.empty()) drain();
        sink_->finish(inputs_, states_, trackMode_, margToggle_, margNz_, margPhasesRecorded_, eval_);
    }

private:
    void drain()
    {
        sink_->sampling = false;
        std::ostringstream out(std::ios::binary);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        writeRecords(out);
        sink_->append(nextBlock_, block_.startEval, block_.phases.size(), out.view());
        block_.initNz.clear();
        block_.phases.clear();
        ++nextBlock_;
    }

    void writeRecords(std::ostream& out)
    {
        const auto writeVal = [&](const auto& v) {
            out.write(reinterpret_cast<const char*>(&v), static_cast<std::streamsize>(sizeof(v)));
        };
        const auto writeSpan = [&](const auto* ptr, std::size_t count) {
            if (count == 0) return;
            out.write(reinterpret_cast<const char*>(ptr),
                      static_cast<std::streamsize>(count * sizeof(*ptr)));
        };

        const std::array<std::uint64_t, 3> bhdr{
            block_.startEval, static_cast<std::uint64_t>(block_.phases.size()), 0ULL
        };
        writeSpan(bhdr.data(), bhdr.size());
        const std::uint32_t nzCnt = static_cast<std::uint32_t>(block_.initNz.size());
        writeVal(nzCnt);
        for (const auto& rec : block_.initNz) {
            const std::array<std::uint32_t, 3> rh{
                rec.stateIdx, rec.leafIdx, static_cast<std::uint32_t>(rec.bytes.size())
            };
            writeSpan(rh.data(), rh.size());
            writeSpan(rec.bytes.data(), rec.bytes.size());
        }
        for (const auto& pr : block_.phases) {
            writeVal(pr.evalIdx);
            const std::uint32_t piCnt = static_cast<std::uint32_t>(pr.inputs.size());
            writeVal(piCnt);
            for (const auto& [idx, val] : pr.inputs) {
                writeVal(idx);
                writeVal(val);
            }
            const std::uint32_t dCnt = static_cast<std::uint32_t>(pr.deltas.size());
            writeVal(dCnt);
            for (const auto& rec : pr.deltas) {
                const std::array<std::uint32_t, 3> dh{
                    rec.stateIdx, rec.leafIdx, static_cast<std::uint32_t>(rec.bytes.size())
                };
                writeSpan(dh.data(), dh.size());
                writeSpan(rec.bytes.data(), rec.bytes.size());
            }
        }
    }

    std::uint64_t blockStart(std::uint32_t idx) const noexcept
    {
        return sink_->startEval + static_cast<std::uint64_t>(idx) * sink_->blockStride;
    }

    std::unique_ptr<SliceSink> sink_;
    bool active_ = false;
    bool initialized_ = false;
    bool flushed_ = false;
    bool inBlock_ = false;
    std::uint64_t eval_ = 0;
    std::uint32_t nextBlock_ = 0;
    std::uint32_t margPhasesRecorded_ = 0;
    std::span<const InputDesc> inputs_{};
    std::span<const StateDesc> states_{};
    std::vector<std::uint8_t> trackMode_;
    std::vector<std::size_t> leafOff_;
    std::vector<std::uint8_t> prevBytes_;
    std::vector<std::uint64_t> prevHashes_;
    std::vector<std::uint32_t> margToggle_;
    std::vector<std::uint32_t> margNz_;
    BlockRecord block_;
};

template<class T>
std::uint64_t readInputLow64(const T& v, std::uint32_t width)
{
    std::uint64_t raw = 0;
    if constexpr (requires { v.data(); v.size(); }) {
        if (!v.empty()) raw = static_cast<std::uint64_t>(v[0]);
    } else {
        raw = grh_runtime::getWord(v, width, 0);
    }
    if (width < 64) raw &= (std::uint64_t{1} << width) - 1;
    return raw;
}

template<class T, class Fn>
void visitLogicLeaf(const T& cell, std::uint32_t width, std::uint32_t leafIdx, Fn&& fn)
{
    std::array<std::uint8_t, Writer::kMaxLeafBytes> buf{};
    const std::uint32_t trackedW = std::min<std::uint32_t>(width, Writer::kMaxLeafBytes * 8);
    const std::uint32_t nBytes = (trackedW + 7) / 8;
    for (std::uint32_t off = 0; off < trackedW; off += 64) {
        const std::uint64_t w = grh_runtime::getWord(cell, width, off);
        const std::uint32_t byteOff = off / 8;
        const std::uint32_t copyBytes = std::min<std::uint32_t>(8, nBytes - byteOff);
        std::memcpy(buf.data() + byteOff, &w, copyBytes);
    }
    fn(leafIdx, buf.data(), nBytes);
}

template<class T, class Fn>
void visitCell(const T& cell, std::uint32_t width, Fn&& fn)
{
    if constexpr (std::is_same_v<T, double> || std::is_same_v<T, std::string>) {
        (void)cell; (void)width; (void)fn;
    } else if constexpr (requires { cell.data(); cell.size(); }) {
        for (std::size_t i = 0; i < cell.size(); ++i)
            visitLogicLeaf(cell[i], width, static_cast<std::uint32_t>(i), fn);
    } else {
        visitLogicLeaf(cell, width, 0u, fn);
    }
}

} // namespace grh_evolution
)cpp";

} // namespace wolvrix::lib::transform::emit
