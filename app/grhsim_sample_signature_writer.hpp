#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace wolvrix::lib::core::sample_replay {

class SampleSignatureWriter {
public:
    SampleSignatureWriter(std::string prefix, std::size_t valueCount,
                          std::string keyPrefix = "v", std::string countColumn = "changed_phases",
                          std::span<const uint8_t> included = {})
        : prefix_(std::move(prefix)), valueCount_(valueCount),
          bytesPerPhase_((valueCount_ + 7) / 8),
          keyPrefix_(std::move(keyPrefix)), countColumn_(std::move(countColumn)), included_(included),
          scratchPath_(prefix_ + ".signature-phases.tmp"),
          scratch_(scratchPath_, std::ios::binary | std::ios::trunc) {
        if (!scratch_) {
            throw std::runtime_error("cannot open signature scratch file: " + scratchPath_.string());
        }
        scratch_.exceptions(std::ios::badbit | std::ios::failbit);
    }

    SampleSignatureWriter(const SampleSignatureWriter&) = delete;
    SampleSignatureWriter& operator=(const SampleSignatureWriter&) = delete;

    ~SampleSignatureWriter() {
        if (!finished_) {
            scratch_.exceptions(std::ios::goodbit);
            scratch_.close();
            std::error_code ignored;
            std::filesystem::remove(scratchPath_, ignored);
        }
    }

    void beginWindow(uint64_t start, uint64_t cycles, uint32_t stride) {
        if (windowOpen_ || !cycles || !stride || cycles >
                std::numeric_limits<uint64_t>::max() / stride) {
            throw std::runtime_error("invalid signature window");
        }
        const auto count = cycles * stride;
        if (count > std::numeric_limits<uint64_t>::max() - phaseCount_) {
            throw std::runtime_error("signature phase count overflow");
        }
        windows_.push_back({start, cycles, stride, phaseCount_, count});
        expectedWindowPhases_ = count;
        observedWindowPhases_ = 0;
        windowOpen_ = true;
    }

    void observe(std::span<const uint8_t> changes) {
        if (!windowOpen_ || observedWindowPhases_ >= expectedWindowPhases_ ||
            changes.size() != bytesPerPhase_) {
            throw std::runtime_error("signature phase does not match the current window");
        }
        if (valueCount_ % 8 && !changes.empty()) {
            const auto validMask = static_cast<uint8_t>((1u << (valueCount_ % 8)) - 1u);
            if (changes.back() & static_cast<uint8_t>(~validMask)) {
                throw std::runtime_error("signature phase has set padding bits");
            }
        }
        scratch_.write(reinterpret_cast<const char*>(changes.data()),
                       static_cast<std::streamsize>(changes.size()));
        ++observedWindowPhases_;
        ++phaseCount_;
    }

    void endWindow() {
        if (!windowOpen_) {
            throw std::runtime_error("no signature window to finish");
        }
        windows_.back().phaseCount = observedWindowPhases_;
        windowOpen_ = false;
    }

    void finish() {
        if (finished_ || windowOpen_) {
            throw std::runtime_error("signature writer cannot be finalized");
        }
        scratch_.close();

        if (phaseCount_ > std::numeric_limits<uint64_t>::max() - 7) {
            throw std::runtime_error("signature phase count is too large");
        }
        const auto bytesPerSignature = static_cast<uint64_t>((phaseCount_ + 7) / 8);
        if (bytesPerSignature > std::numeric_limits<std::size_t>::max()) {
            throw std::runtime_error("signature row is too large");
        }
        if (phaseCount_ && bytesPerPhase_ > std::numeric_limits<uint64_t>::max() / phaseCount_) {
            throw std::runtime_error("signature scratch offset is too large");
        }
        const auto scratchFileBytes = phaseCount_ * bytesPerPhase_;
        std::vector<uint8_t> phase(bytesPerPhase_);
        std::vector<uint8_t> nonzero(valueCount_, 0);
        std::ifstream source(scratchPath_, std::ios::binary);
        if (!source) {
            throw std::runtime_error("cannot read signature scratch file: " + scratchPath_.string());
        }
        for (uint64_t phaseIndex = 0; phaseIndex < phaseCount_; ++phaseIndex) {
            if (!source.read(reinterpret_cast<char*>(phase.data()),
                             static_cast<std::streamsize>(phase.size()))) {
                throw std::runtime_error("truncated signature scratch file");
            }
            for (std::size_t byteIndex = 0; byteIndex < phase.size(); ++byteIndex) {
                auto bits = phase[byteIndex];
                while (bits) {
                    const auto bit = std::countr_zero(static_cast<unsigned>(bits));
                    const auto value = byteIndex * 8 + bit;
                    bits &= static_cast<uint8_t>(bits - 1);
                    if (included_.empty() || included_[value]) {
                        nonzero[value] = 1;
                    }
                }
            }
        }
        if (source.peek() != std::char_traits<char>::eof()) {
            throw std::runtime_error("signature scratch file has trailing data");
        }
        source.close();
        const auto nonzeroCount = static_cast<uint64_t>(
            std::count(nonzero.begin(), nonzero.end(), uint8_t{1}));
        constexpr uint64_t headerBytes = 8 + 3 * sizeof(uint64_t);
        if (valueCount_ > (std::numeric_limits<uint64_t>::max() - headerBytes) / sizeof(uint64_t)) {
            throw std::runtime_error("signature offset table is too large");
        }
        const auto rowsStart = headerBytes + valueCount_ * sizeof(uint64_t);
        constexpr auto zeroOffset = std::numeric_limits<uint64_t>::max();
        constexpr auto absentOffset = zeroOffset - 1;
        std::vector<uint64_t> offsets(valueCount_, zeroOffset);
        uint64_t nextOffset = rowsStart;
        for (std::size_t value = 0; value < valueCount_; ++value) {
            if (!included_.empty() && !included_[value]) {
                offsets[value] = absentOffset;
                continue;
            }
            if (!nonzero[value]) {
                continue;
            }
            offsets[value] = nextOffset;
            if (nextOffset >= absentOffset || bytesPerSignature > absentOffset - nextOffset) {
                throw std::runtime_error("signature output offset overflow");
            }
            nextOffset += bytesPerSignature;
        }

        auto binary = open(prefix_ + ".signatures.bin", std::ios::binary | std::ios::trunc);
        binary.write("GrhSig01", 8);
        writeLittle(binary, static_cast<uint64_t>(valueCount_));
        writeLittle(binary, phaseCount_);
        writeLittle(binary, nonzeroCount);
        for (const auto offset : offsets) {
            writeLittle(binary, offset);
        }
        auto index = open(prefix_ + ".signatures.tsv", std::ios::out | std::ios::trunc);
        const auto* keyType = keyPrefix_ == "o" ? "operation" : "value";
        index << keyType << "_key\t" << keyType << "_id\tbyte_offset\tbyte_count\t" << countColumn_ << '\n';
        auto zeros = open(prefix_ + ".signatures.zero.tsv", std::ios::out | std::ios::trunc);
        zeros << keyType << "_key\t" << keyType << "_id\n";
        for (std::size_t value = 0; value < valueCount_; ++value) {
            if (offsets[value] == zeroOffset) {
                zeros << keyPrefix_ << ':' << value + 1 << '\t' << value + 1 << '\n';
            }
        }

        constexpr std::size_t valuesPerBlock = 65536;
        const auto bytesPerSignatureSize = static_cast<std::size_t>(bytesPerSignature);
        const auto capacity = std::min(valueCount_, valuesPerBlock);
        if (capacity && bytesPerSignatureSize > std::numeric_limits<std::size_t>::max() / capacity) {
            throw std::runtime_error("signature block is too large");
        }
        std::vector<uint8_t> rows(capacity * bytesPerSignatureSize);
        const auto bytesPerBlock = (capacity + 7) / 8;
        std::vector<uint8_t> phaseBlock(bytesPerBlock);
        std::ifstream transposeSource(scratchPath_, std::ios::binary);
        if (!transposeSource) {
            throw std::runtime_error("cannot reopen signature scratch file");
        }
        for (std::size_t blockStart = 0; blockStart < valueCount_; blockStart += valuesPerBlock) {
            const auto blockValues = std::min(valuesPerBlock, valueCount_ - blockStart);
            const auto blockBytes = (blockValues + 7) / 8;
            const auto blockRowBytes = blockValues * bytesPerSignatureSize;
            std::fill_n(rows.begin(), blockRowBytes, 0);
            for (uint64_t phaseIndex = 0; phaseIndex < phaseCount_; ++phaseIndex) {
                const auto scratchOffset = phaseIndex * bytesPerPhase_ + blockStart / 8;
                if (scratchOffset > scratchFileBytes || blockBytes > scratchFileBytes - scratchOffset ||
                    scratchOffset > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max())) {
                    throw std::runtime_error("signature scratch offset exceeds file size");
                }
                transposeSource.seekg(static_cast<std::streamoff>(scratchOffset));
                if (!transposeSource.read(reinterpret_cast<char*>(phaseBlock.data()),
                                          static_cast<std::streamsize>(blockBytes))) {
                    throw std::runtime_error("cannot read signature scratch block");
                }
                for (std::size_t byteIndex = 0; byteIndex < blockBytes; ++byteIndex) {
                    auto bits = phaseBlock[byteIndex];
                    while (bits) {
                        const auto bit = std::countr_zero(static_cast<unsigned>(bits));
                        const auto localValue = byteIndex * 8 + bit;
                        bits &= static_cast<uint8_t>(bits - 1);
                        auto& signature = rows[localValue * bytesPerSignatureSize + phaseIndex / 8];
                        signature |= static_cast<uint8_t>(1u << (phaseIndex % 8));
                    }
                }
            }
            for (std::size_t localValue = 0; localValue < blockValues; ++localValue) {
                const auto value = blockStart + localValue;
                if (!nonzero[value]) {
                    continue;
                }
                const auto* row = rows.data() + localValue * bytesPerSignatureSize;
                binary.write(reinterpret_cast<const char*>(row),
                             static_cast<std::streamsize>(bytesPerSignatureSize));
                uint64_t changes = 0;
                for (std::size_t byte = 0; byte < bytesPerSignatureSize; ++byte) {
                    changes += static_cast<uint64_t>(std::popcount(static_cast<unsigned>(row[byte])));
                }
                index << keyPrefix_ << ':' << value + 1 << '\t' << value + 1 << '\t' << offsets[value] << '\t'
                      << bytesPerSignature << '\t' << changes << '\n';
            }
        }
        transposeSource.close();

        auto windowIndex = open(prefix_ + ".signatures.windows.tsv", std::ios::out | std::ios::trunc);
        windowIndex << "window_start\tcycles\tstride\tbit_offset\tphase_count\n";
        for (const auto& window : windows_) {
            windowIndex << window.start << '\t' << window.cycles << '\t' << window.stride << '\t'
                        << window.bitOffset << '\t' << window.phaseCount << '\n';
        }
        binary.close();
        index.close();
        zeros.close();
        windowIndex.close();
        std::filesystem::remove(scratchPath_);
        finished_ = true;
    }

private:
    struct Window {
        uint64_t start;
        uint64_t cycles;
        uint32_t stride;
        uint64_t bitOffset;
        uint64_t phaseCount;
    };

    static std::ofstream open(const std::string& path, std::ios::openmode mode) {
        std::ofstream output(path, mode);
        if (!output) {
            throw std::runtime_error("cannot open signature output: " + path);
        }
        output.exceptions(std::ios::badbit | std::ios::failbit);
        return output;
    }

    template<typename T>
    static void writeLittle(std::ostream& output, T value) {
        for (std::size_t byte = 0; byte < sizeof(T); ++byte) {
            output.put(static_cast<char>((value >> (byte * 8)) & 0xff));
        }
    }

    std::string prefix_;
    std::size_t valueCount_;
    std::size_t bytesPerPhase_;
    std::string keyPrefix_;
    std::string countColumn_;
    std::span<const uint8_t> included_;
    std::filesystem::path scratchPath_;
    std::ofstream scratch_;
    std::vector<Window> windows_;
    uint64_t phaseCount_ = 0;
    uint64_t expectedWindowPhases_ = 0;
    uint64_t observedWindowPhases_ = 0;
    bool windowOpen_ = false;
    bool finished_ = false;
};

} // namespace wolvrix::lib::core::sample_replay
