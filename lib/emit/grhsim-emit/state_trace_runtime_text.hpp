#pragma once

#include <string_view>

namespace wolvrix::lib::transform::emit {

// Included only in the model API source when -gen-emit-state-trace=1 is enabled.
inline constexpr std::string_view stateTraceRuntimeHeader = R"cpp(
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace grh_state_trace {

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

    explicit Writer(const grh_runtime::RuntimeOptions& runtimeOptions)
        : opts_(runtimeOptions.stateTrace)
    {
        applyPlusargs(runtimeOptions.plusargs);
        if (opts_.path.empty())
            return;
        if (opts_.blockLength == 0)
            opts_.blockLength = 64;
        if (opts_.blockLength > 64)
            opts_.blockLength = 64;
        if (opts_.blocks == 0)
            opts_.blocks = 1;
        if (opts_.blockStride < opts_.blockLength)
            opts_.blockStride = opts_.blockLength;
        active_ = true;
    }

    bool active() const noexcept { return active_ && !flushed_; }

    bool needsPreSnapshot() const noexcept
    {
        if (!active_ || flushed_)
            return false;
        if (opts_.marginalPhases > 0 && eval_ == opts_.startEval && !margSeeded_)
            return true;
        if (nextBlock_ < opts_.blocks && eval_ == blockStart(nextBlock_) && !inBlock_)
            return true;
        return false;
    }

    bool wantsPostSample() const noexcept
    {
        if (!active_ || flushed_)
            return false;
        const bool wantMarg = opts_.marginalPhases > 0 &&
                              eval_ >= opts_.startEval &&
                              eval_ < opts_.startEval + opts_.marginalPhases;
        const bool wantBlk = inBlock_;
        return wantMarg || wantBlk;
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
            if (!st.isArray || tot <= opts_.maxArraySnapshotBytes) {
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

        const bool startingBlock = (nextBlock_ < opts_.blocks && eval_ == blockStart(nextBlock_) && !inBlock_);
        const bool startingMarg = (opts_.marginalPhases > 0 && eval_ == opts_.startEval && !margSeeded_);

        BlockRecord* blk = nullptr;
        if (startingBlock) {
            blocks_.emplace_back();
            blk = &blocks_.back();
            blk->startEval = eval_;
            blk->phases.reserve(opts_.blockLength);
            inBlock_ = true;
        }
        if (startingMarg)
            margSeeded_ = true;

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
                    if (blk) {
                        bool nz = false;
                        for (std::uint32_t b = 0; b < n; ++b) {
                            if (ptr[b] != 0) { nz = true; break; }
                        }
                        if (nz) {
                            LeafDelta ld;
                            ld.stateIdx = si;
                            ld.leafIdx = leafIdx;
                            ld.bytes.assign(ptr, ptr + n);
                            blk->initNz.push_back(std::move(ld));
                        }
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

        const bool wantMarg = opts_.marginalPhases > 0 &&
                              eval_ >= opts_.startEval &&
                              eval_ < opts_.startEval + opts_.marginalPhases;
        PhaseRecord* phase = nullptr;
        if (inBlock_) {
            auto& blk = blocks_.back();
            blk.phases.emplace_back();
            phase = &blk.phases.back();
            phase->evalIdx = eval_;
            phase->inputs.reserve(inputs_.size());
            for (std::uint32_t ii = 0; ii < inputs_.size(); ++ii) {
                const std::uint64_t v = readInput(ii);
                if (v != 0)
                    phase->inputs.emplace_back(ii, v);
            }
        }

        if (wantMarg)
            ++margPhasesRecorded_;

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
                        if (phase) {
                            LeafDelta ld;
                            ld.stateIdx = si;
                            ld.leafIdx = leafIdx;
                            ld.bytes.assign(ptr, ptr + n);
                            phase->deltas.push_back(std::move(ld));
                        }
                    }
                    if (wantMarg && !anyNz) {
                        for (std::uint32_t b = 0; b < n; ++b) {
                            if (ptr[b] != 0) { anyNz = true; break; }
                        }
                    }
                });
                if (wantMarg) {
                    if (anyChanged) ++margToggle_[si];
                    if (anyNz) ++margNz_[si];
                }
            } else if (mode == 2 && wantMarg) {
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
        if (inBlock_ && !blocks_.empty() && blocks_.back().phases.size() >= opts_.blockLength) {
            inBlock_ = false;
            ++nextBlock_;
        }
        ++eval_;
        const bool blocksDone = (nextBlock_ >= opts_.blocks);
        const bool margDone = (opts_.marginalPhases == 0) ||
                              (eval_ >= opts_.startEval + opts_.marginalPhases);
        if (blocksDone && margDone)
            flush();
    }

    void flush()
    {
        if (!active_ || flushed_)
            return;
        flushed_ = true;
        if (!initialized_ || blocks_.empty())
            return;

        std::ofstream out(opts_.path, std::ios::binary | std::ios::trunc);
        if (!out)
            throw std::runtime_error("Failed to open GrhSrc02 output file: " + opts_.path);

        const auto writeVal = [&](const auto& v) {
            out.write(reinterpret_cast<const char*>(&v), static_cast<std::streamsize>(sizeof(v)));
        };
        const auto writeSpan = [&](const auto* ptr, std::size_t count) {
            if (count == 0) return;
            out.write(reinterpret_cast<const char*>(ptr),
                      static_cast<std::streamsize>(count * sizeof(*ptr)));
        };

        out.write("GrhSrc02", 8);
        std::uint32_t validBlocks = 0;
        for (const auto& blk : blocks_)
            if (!blk.phases.empty()) ++validBlocks;

        const std::array<std::uint32_t, 6> hdr{
            static_cast<std::uint32_t>(states_.size()),
            static_cast<std::uint32_t>(inputs_.size()),
            validBlocks,
            0u,
            margPhasesRecorded_,
            0u,
        };
        writeSpan(hdr.data(), hdr.size());

        for (const auto& in : inputs_) {
            const std::uint32_t len = static_cast<std::uint32_t>(std::strlen(in.name));
            const std::array<std::uint32_t, 2> meta{len, in.width};
            writeSpan(meta.data(), meta.size());
            if (len > 0) out.write(in.name, static_cast<std::streamsize>(len));
        }

        for (const auto& st : states_) {
            const std::uint32_t len = static_cast<std::uint32_t>(std::strlen(st.name));
            const std::array<std::uint32_t, 5> meta{
                len, st.width, st.leafCount, st.leafBytes, static_cast<std::uint32_t>(st.isArray)
            };
            writeSpan(meta.data(), meta.size());
            if (len > 0) out.write(st.name, static_cast<std::streamsize>(len));
        }

        writeSpan(margToggle_.data(), margToggle_.size());
        writeSpan(margNz_.data(), margNz_.size());

        for (const auto& blk : blocks_) {
            if (blk.phases.empty())
                continue;
            const std::array<std::uint64_t, 3> bhdr{
                blk.startEval, static_cast<std::uint64_t>(blk.phases.size()), 0ULL
            };
            writeSpan(bhdr.data(), bhdr.size());
            const std::uint32_t nzCnt = static_cast<std::uint32_t>(blk.initNz.size());
            writeVal(nzCnt);
            for (const auto& rec : blk.initNz) {
                const std::array<std::uint32_t, 3> rh{
                    rec.stateIdx, rec.leafIdx, static_cast<std::uint32_t>(rec.bytes.size())
                };
                writeSpan(rh.data(), rh.size());
                writeSpan(rec.bytes.data(), rec.bytes.size());
            }
            for (const auto& pr : blk.phases) {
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
        out.flush();
        if (!out)
            throw std::runtime_error("Failed while writing GrhSrc02 file: " + opts_.path);
    }

private:
    std::uint64_t blockStart(std::uint32_t idx) const noexcept
    {
        return opts_.startEval + static_cast<std::uint64_t>(idx) * opts_.blockStride;
    }

    static bool parseU64(std::string_view sv, std::uint64_t& out) noexcept
    {
        if (sv.empty()) return false;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
        return ec == std::errc{} && ptr == sv.data() + sv.size();
    }

    void applyPlusargs(const std::vector<std::string>& plusargs)
    {
        for (const auto& raw : plusargs) {
            std::string_view sv = raw;
            if (!sv.empty() && sv.front() == '+') sv.remove_prefix(1);
            std::uint64_t val = 0;
            if (sv.starts_with("grhsim-state-trace=")) {
                opts_.path = std::string(sv.substr(19));
            } else if (sv.starts_with("grhsim-state-trace-start=") && parseU64(sv.substr(25), val)) {
                opts_.startEval = val;
            } else if (sv.starts_with("grhsim-state-trace-blocks=") && parseU64(sv.substr(26), val) && val > 0) {
                opts_.blocks = static_cast<std::uint32_t>(std::min<std::uint64_t>(val, 4096));
            } else if (sv.starts_with("grhsim-state-trace-length=") && parseU64(sv.substr(26), val) && val > 0) {
                opts_.blockLength = static_cast<std::uint32_t>(std::min<std::uint64_t>(val, 64));
            } else if (sv.starts_with("grhsim-state-trace-stride=") && parseU64(sv.substr(26), val) && val > 0) {
                opts_.blockStride = static_cast<std::uint32_t>(std::min<std::uint64_t>(val, 10'000'000));
            } else if (sv.starts_with("grhsim-state-trace-marginals=") && parseU64(sv.substr(29), val)) {
                opts_.marginalPhases = static_cast<std::uint32_t>(std::min<std::uint64_t>(val, 10'000'000));
            }
        }
    }

    grh_runtime::StateTraceOptions opts_{};
    bool active_ = false;
    bool initialized_ = false;
    bool flushed_ = false;
    bool margSeeded_ = false;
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
    std::vector<BlockRecord> blocks_;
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

} // namespace grh_state_trace
)cpp";

} // namespace wolvrix::lib::transform::emit
