#include "transform/grhsim-guide/model.hpp"
#include "transform/grhsim-guide/hot-classification.hpp"

#include "internal.hpp"

#include "../scalar-logic.hpp"
#include "core/detail/serialization_ids.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-partition/events.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(__BMI2__)
#include <immintrin.h>
#endif

namespace wolvrix::lib::transform::guide {
namespace {

template <typename WordAt>
std::size_t countWords(std::size_t samples, WordAt wordAt) noexcept
{
    const auto fullWords = samples / 64;
    std::size_t result = 0;
    for (std::size_t i = 0; i < fullWords; ++i)
        result += std::popcount(wordAt(i));
    if (const auto tailBits = samples % 64) {
        const auto mask = (std::uint64_t{1} << tailBits) - 1;
        result += std::popcount(wordAt(fullWords) & mask);
    }
    return result;
}

[[noreturn]] void invalidFile(const std::filesystem::path& path, std::string_view reason)
{
    throw std::runtime_error(path.string() + ": " + std::string(reason));
}

std::uint64_t readLittle(std::istream& source, const std::filesystem::path& path)
{
    std::array<unsigned char, 8> bytes{};
    if (!source.read(reinterpret_cast<char*>(bytes.data()), bytes.size()))
        invalidFile(path, "truncated signature header or offset table");
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i)
        value |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
    return value;
}

struct Sat2LutEntry {
    std::uint8_t nextState;
    std::uint8_t mispredicts;
};

constexpr std::array<std::array<Sat2LutEntry, 256>, 4> makeSat2Lut() noexcept
{
    std::array<std::array<Sat2LutEntry, 256>, 4> lut{};
    for (unsigned s0 = 0; s0 < 4; ++s0) {
        for (unsigned byte = 0; byte < 256; ++byte) {
            std::uint8_t s = static_cast<std::uint8_t>(s0);
            std::uint8_t miss = 0;
            for (unsigned b = 0; b < 8; ++b) {
                const bool y = ((byte >> b) & 1u) != 0;
                const bool pred = (s >= 2u);
                miss += static_cast<std::uint8_t>(pred != y);
                if (y) {
                    if (s < 3u)
                        ++s;
                } else {
                    if (s > 0u)
                        --s;
                }
            }
            lut[s0][byte] = {s, miss};
        }
    }
    return lut;
}

inline constexpr auto kSat2Lut = makeSat2Lut();

inline std::uint64_t packMaskedBits(Word valueWord, Word execMask) noexcept
{
#if defined(__BMI2__)
    return _pext_u64(valueWord, execMask);
#else
    std::uint64_t packed = 0;
    Word m = execMask;
    unsigned outBit = 0;
    while (m) {
        const unsigned pos = static_cast<unsigned>(std::countr_zero(m));
        packed |= ((valueWord >> pos) & Word{1}) << outBit++;
        m &= m - 1;
    }
    return packed;
#endif
}

std::atomic<std::uint64_t> gNextFoldId{1};

bool parseNumber(std::string_view field, std::size_t& value)
{
    const auto end = field.data() + field.size();
    const auto [ptr, error] = std::from_chars(field.data(), end, value);
    return error == std::errc{} && ptr == end;
}

struct TsvTopologyTag {
    bool hasThreads = false;
    bool hasCcds = false;
    std::uint32_t threads = 0;
    std::uint32_t ccds = 0;
};

void parseTopologyComment(std::string_view line, TsvTopologyTag& tag) noexcept
{
    // Supports "#topology threads=64 ccds=8" (whitespace-separated key=value tokens).
    if (!line.starts_with("#topology"))
        return;
    std::string_view rest = line.substr(9);
    while (!rest.empty()) {
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t'))
            rest.remove_prefix(1);
        if (rest.empty())
            break;
        const auto sp = rest.find_first_of(" \t");
        const auto tok = (sp == std::string_view::npos) ? rest : rest.substr(0, sp);
        if (tok.starts_with("threads=")) {
            std::size_t v = 0;
            if (parseNumber(tok.substr(8), v) && v > 0) {
                tag.hasThreads = true;
                tag.threads = static_cast<std::uint32_t>(v);
            }
        } else if (tok.starts_with("ccds=")) {
            std::size_t v = 0;
            if (parseNumber(tok.substr(5), v) && v > 0) {
                tag.hasCcds = true;
                tag.ccds = static_cast<std::uint32_t>(v);
            }
        }
        if (sp == std::string_view::npos)
            break;
        rest.remove_prefix(sp + 1);
    }
}

void verifyTsvTopologyCompatible(const std::filesystem::path& path, const TsvTopologyTag& tag,
                                 const TargetTopology& target, bool allowCrossTopology)
{
    if (allowCrossTopology || target.simThreads == 0)
        return;
    if (tag.hasThreads && tag.threads != target.simThreads) {
        invalidFile(path, "TSV #topology threads=" + std::to_string(tag.threads) +
                              " mismatches target-threads=" + std::to_string(target.simThreads) +
                              " (pass -allow-cross-topology-tsv to override)");
    }
    if (tag.hasCcds && tag.ccds != target.ccdCount) {
        invalidFile(path, "TSV #topology ccds=" + std::to_string(tag.ccds) +
                              " mismatches target ccd-count=" + std::to_string(target.ccdCount) +
                              " (pass -allow-cross-topology-tsv to override)");
    }
}

SizeTable readSizes(const std::filesystem::path& path)
{
    std::ifstream source(path);
    std::string line;
    if (!std::getline(source, line) || line != "kind\twidth\tsize")
        invalidFile(path, "expected a size table with kind, width, and size columns");
    SizeTable sizes;
    while (std::getline(source, line)) {
        const auto kindEnd = line.find('\t');
        const auto widthEnd = line.find('\t', kindEnd + 1);
        if (kindEnd == std::string::npos || widthEnd == std::string::npos)
            invalidFile(path, "invalid size table row");
        const std::string_view row(line);
        const auto kind = core::parseOperationKind(row.substr(0, kindEnd));
        std::size_t width = 0;
        std::size_t size = 0;
        if (!kind || !parseNumber(row.substr(kindEnd + 1, widthEnd - kindEnd - 1), width) ||
            !parseNumber(row.substr(widthEnd + 1), size) || estimateEmissionSize(*kind, width) != size)
            invalidFile(path, "size table row does not match a known emission size");
        if (!sizes.emplace(std::pair{*kind, width}, size).second)
            invalidFile(path, "duplicate kind and width in size table");
    }
    if (!source.eof())
        invalidFile(path, "cannot read size table");
    return sizes;
}

namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

constexpr auto active = allActiveWord;
constexpr Word resetAsserted = 0x000000000000000full;
constexpr Word resetChanges = 0x0000000000000011ull;
constexpr Word rising = 0x5555555555555555ull;
constexpr Word controlTruth = 0x3333333333333333ull;
constexpr Word controlChanges = 0x0101010101010101ull;
constexpr Word dataTruth = 0x0f0f0f0f0f0f0f0full;
constexpr Word dataChanges = 0x1111111111111111ull;
constexpr Word stateTruth = 0x0505050505050505ull;
constexpr Word equalityTruth = 0x0101010101010101ull;
constexpr Word orderingTruth = 0x0303030303030303ull;
constexpr Word allBitsTruth = 0x0404040404040404ull;
constexpr Word parityTruth = 0x5a5a5a5a5a5a5a5aull;

enum class PortClass { Reset, ResetLow, Clock, Control, Data };

PortClass classifyPort(const core::Graph& graph, core::ValueId value, std::string name)
{
    if (graph.valueWidth(value) != 1 || graph.valueType(value) != core::ValueType::Logic)
        return PortClass::Data;
    for (auto& ch : name) {
        if (ch >= 'A' && ch <= 'Z')
            ch += 'a' - 'A';
    }
    const auto matches = [&](std::string_view suffix) {
        return name == suffix || (name.size() > suffix.size() && name.ends_with(suffix) &&
                                  name[name.size() - suffix.size() - 1] == '_');
    };
    if (matches("reset_n") || matches("resetn") || matches("rst_n") || matches("rstn") ||
        matches("aresetn") || matches("resetb") || matches("rstb"))
        return PortClass::ResetLow;
    if (matches("reset") || matches("rst") || matches("areset"))
        return PortClass::Reset;
    if (matches("clock") || matches("clk"))
        return PortClass::Clock;
    return PortClass::Control;
}

std::pair<Word, Word> portRecords(PortClass kind)
{
    switch (kind) {
    case PortClass::Reset: return {resetAsserted, resetChanges};
    case PortClass::ResetLow: return {~resetAsserted, resetChanges};
    case PortClass::Clock: return {rising, active};
    case PortClass::Control: return {controlTruth, controlChanges};
    case PortClass::Data: return {dataTruth, dataChanges};
    }
    return {active, active};
}

using ResetPorts = std::unordered_map<core::ValueId, PortClass, core::ValueIdHash>;

Word edgeTruth(const core::Graph& graph, core::OperationId op, core::ValueId signal, const ResetPorts& resets)
{
    const auto edge = graph.opAttrRange(op).find("edge");
    const auto sense = edge ? edge->value().asString() : std::string_view{};
    while (const auto producer = graph.valueDef(signal)) {
        if (graph.opKind(producer) != grh::op::assign)
            break;
        signal = graph.opOperands(producer).front();
    }
    if (const auto reset = resets.find(signal); reset != resets.end()) {
        const Word assertPhase = 1;
        const Word deassertPhase = Word{1} << 4;
        const auto rise = reset->second == PortClass::Reset ? assertPhase : deassertPhase;
        const auto fall = reset->second == PortClass::Reset ? deassertPhase : assertPhase;
        return sense == "posedge" ? rise : sense == "negedge" ? fall : rise | fall;
    }
    return sense == "posedge" ? rising : sense == "negedge" ? ~rising : active;
}

Word operationTruth(const core::Graph& graph, core::OperationId op, std::span<const Word> truth,
                    const SerializedIndex& values, const ResetPorts& resets)
{
    const auto operands = graph.opOperands(op);
    const auto get = [&](std::size_t i) { return truth[values.find(graph.id(), operands[i])]; };
    const auto bit = [&](std::size_t i) { return graph.valueWidth(operands[i]) == 1; };
    using namespace grh::op;
    switch (graph.opKind(op)) {
    case constant: {
        const auto result = graph.opResults(op).front();
        const auto literal = detail::logicLiteral(graph, result, std::numeric_limits<std::int32_t>::max());
        return literal ? (static_cast<bool>(literal->reductionOr()) ? active : Word{0}) : dataTruth;
    }
    case assign:
    case reduceOr: return get(0);
    case logicNot:
    case reduceNor: return ~get(0);
    case logicAnd: return get(0) & get(1);
    case logicOr: return get(0) | get(1);
    case bitNot: return bit(0) ? ~get(0) : dataTruth;
    case bitAnd: return bit(0) && bit(1) ? get(0) & get(1) : dataTruth;
    case bitOr: return bit(0) && bit(1) ? get(0) | get(1) : dataTruth;
    case bitXor: return bit(0) && bit(1) ? get(0) ^ get(1) : parityTruth;
    case bitXnor: return bit(0) && bit(1) ? ~(get(0) ^ get(1)) : ~parityTruth;
    case mux: return (get(0) & get(1)) | (~get(0) & get(2));
    case eq:
    case caseEq:
    case wildcardEq: return equalityTruth;
    case ne:
    case caseNe:
    case wildcardNe: return ~equalityTruth;
    case lt:
    case gt: return orderingTruth;
    case le:
    case ge: return ~orderingTruth;
    case reduceAnd: return bit(0) ? get(0) : allBitsTruth;
    case reduceNand: return bit(0) ? ~get(0) : ~allBitsTruth;
    case reduceXor: return bit(0) ? get(0) : parityTruth;
    case reduceXnor: return bit(0) ? ~get(0) : ~parityTruth;
    case registerReadPort:
    case registerReadArrayPort:
    case latchReadPort: return stateTruth;
    case sim::op::edgeDetect: return edgeTruth(graph, op, operands.front(), resets);
    default: return dataTruth;
    }
}

// Keep truth slots for the same operand roles as the profile source. Event
// OR gates also expose their intermediate gate records.
std::vector<Word> conditionRecords(const core::Graph& graph, std::span<const Word> truth,
                                   const SerializedIndex& values)
{
    std::vector<Word> records(truth.size(), active);
    const auto mark = [&](core::ValueId value) {
        const auto id = values.find(graph.id(), value);
        records[id] = truth[id];
    };
    std::vector<core::ValueId> gates;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        const auto args = graph.opOperands(operation);
        if (kind == grh::op::mux && !args.empty()) {
            mark(args[0]);
        } else if (kind == grh::op::combArrayUpdate) {
            for (const auto update : grh::CombArrayUpdateView(graph, operation))
                mark(update.enable);
        } else if (kind == sim::op::edgeDetect) {
            for (const auto pulse : graph.opResults(operation))
                mark(pulse);
        } else if (kind == sim::op::latchWritePort && args.size() == 3) {
            mark(args[0]);
            mark(args.back());
        } else if ((sim::isWriter(kind) || kind == sim::op::systemTask || kind == sim::op::dpicCall) &&
                   args.size() >= 2) {
            gates.push_back(args[0]);
            mark(args[1]);
            if (kind == sim::op::registerWriteMaskPort || kind == sim::op::registerWriteArrayMaskPort)
                mark(args.back());
        }
    }
    std::vector<bool> visited(truth.size());
    while (!gates.empty()) {
        const auto gate = gates.back();
        gates.pop_back();
        const auto id = values.find(graph.id(), gate);
        if (!id || visited[id])
            continue;
        visited[id] = true;
        mark(gate);
        const auto producer = graph.valueDef(gate);
        if (producer && graph.opKind(producer) == grh::op::bitOr) {
            const auto args = graph.opOperands(producer);
            if (args.size() == 2)
                gates.insert(gates.end(), args.begin(), args.end());
        }
    }
    return records;
}

struct SampleWindow {
    std::size_t cycle;
    std::size_t cycles;
    std::size_t stride;
    std::size_t offset;
    std::size_t phases;

    bool operator==(const SampleWindow&) const = default;
};

std::vector<SampleWindow> readWindows(const std::filesystem::path& path, std::size_t phases)
{
    std::ifstream source(path);
    std::string line;
    if (!std::getline(source, line) || line != "window_start\tcycles\tstride\tbit_offset\tphase_count")
        invalidFile(path, "invalid window index header");
    std::vector<SampleWindow> windows;
    std::size_t offset = 0;
    while (std::getline(source, line)) {
        std::string_view row(line);
        std::array<std::size_t, 5> fields{};
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const auto tab = row.find('\t');
            if ((tab == row.npos) != (i + 1 == fields.size()) || !parseNumber(row.substr(0, tab), fields[i]))
                invalidFile(path, "invalid window index row");
            if (tab != row.npos)
                row.remove_prefix(tab + 1);
        }
        const SampleWindow window{fields[0], fields[1], fields[2], fields[3], fields[4]};
        if (!window.cycles || !window.stride || !window.phases ||
            (window.phases - 1) / window.stride >= window.cycles ||
            window.offset != offset || window.phases > phases - offset)
            invalidFile(path, "window index does not cover consecutive signature bits");
        offset += window.phases;
        windows.push_back(window);
    }
    if (!source.eof() || offset != phases)
        invalidFile(path, "window index does not match signature length");
    return windows;
}

std::vector<WindowWord> windowWords(const std::filesystem::path& prefix, std::size_t phases)
{
    std::vector<SampleWindow> windows;
    if (!prefix.empty()) {
        for (const auto suffix : {".need.signatures.windows.tsv", ".signatures.windows.tsv",
                                  ".tru.signatures.windows.tsv", ".state.signatures.windows.tsv"}) {
            auto path = prefix;
            path += suffix;
            if (std::filesystem::exists(path)) {
                auto candidate = readWindows(path, phases);
                if (!windows.empty() && candidate != windows)
                    invalidFile(path, "inconsistent sampling windows");
                windows = std::move(candidate);
            }
        }
    }
    if (windows.empty())
        windows.push_back({0, phases, 1, 0, phases});
    std::vector<WindowWord> chunks;
    for (const auto& window : windows) {
        const auto begin = window.offset;
        const auto end = begin + window.phases;
        for (auto word = begin / 64; word <= (end - 1) / 64; ++word) {
            const auto first = word == begin / 64;
            auto mask = first ? active << (begin % 64) : active;
            if (word == (end - 1) / 64 && end % 64)
                mask &= (Word{1} << (end % 64)) - 1;
            chunks.push_back({word, mask, first});
        }
    }
    return chunks;
}

template <class Truth>
Word predefinedWriteChanges(const core::Graph& graph, core::OperationId op, Truth truth)
{
    const auto kind = graph.opKind(op);
    const auto args = graph.opOperands(op);
    const bool latch = kind == sim::op::latchWritePort;
    const bool masked = latch || kind == sim::op::registerWriteMaskPort || kind == sim::op::registerWriteArrayMaskPort;
    const auto fire = latch ? active : truth(args[0]);
    return fire & truth(args[latch ? 0 : 1]) & (masked ? truth(args.back()) : active);
}

void foldWords(std::span<Word> result, std::span<const WindowWord> chunks, std::span<const Word> hits,
               BitView raw, BitView stateChanges, bool readBeforeWrite, BitView callCondition)
{
    std::ranges::fill(result, Word{0});
    bool pending = false;
    Word previousNotification = 0;
    for (const auto& chunk : chunks) {
        const auto i = chunk.index;
        if (chunk.first) {
            pending = false;
            previousNotification = 0;
        }
        const auto hit = hits[i] & chunk.mask;
        Word activity = raw.words[i];
        Word later = callCondition.words.empty() ? 0 : (callCondition.words[i] & hit);
        if (!stateChanges.words.empty()) {
            if (readBeforeWrite)
                later |= stateChanges.words[i] & chunk.mask;
            else
                activity |= stateChanges.words[i];
        }
        activity |= (later << 1) | previousNotification;
        previousNotification = later >> 63;
        activity &= chunk.mask;
        // Adding activity at non-hit bits propagates a carry through the ones
        // of ~hit. It stops at the first eligible phase, including across words.
        const auto missed = ~hit;
        const auto sum = missed + (activity & missed);
        const auto withCarry = sum + static_cast<Word>(pending);
        pending = sum < missed || withCarry < sum;
        result[i] |= hit & (activity | withCarry);
    }
}

std::pair<double, double> weightedTransitionProb(std::span<const Word> words,
                                                 std::span<const WorkloadSpan> workloads) noexcept
{
    double weightSum = 0.0;
    double blend = 0.0;
    double maxVal = 0.0;
    for (const auto& wl : workloads) {
        std::size_t hits = 0;
        for (std::size_t i = 0; i < wl.wordCount; ++i)
            hits += std::popcount(words[wl.wordBegin + i]);
        const double p = wl.validTransitions > 0
            ? static_cast<double>(hits) / static_cast<double>(wl.validTransitions)
            : 0.0;
        blend += wl.weight * p;
        weightSum += wl.weight;
        maxVal = std::max(maxVal, p);
    }
    if (weightSum > 0.0)
        blend /= weightSum;
    return {blend, maxVal};
}

} // namespace

SignatureRows SignatureRows::singleWords(std::vector<Word> records)
{
    SignatureRows rows;
    rows.samples = 64;
    rows.wordsPerRow = 1;
    rows.offsets.resize(records.size());
    for (std::size_t i = 0; i < records.size(); ++i)
        rows.offsets[i] = i;
    rows.words = std::move(records);
    return rows;
}

SignatureRows SignatureRows::load(const std::filesystem::path& path, std::size_t expectedKeys, bool allowAbsent)
{
    std::ifstream source(path, std::ios::binary);
    std::array<char, 8> magic{};
    if (!source)
        invalidFile(path, "cannot open signature file");
    if (!source.read(magic.data(), magic.size()) || std::string_view(magic.data(), magic.size()) != "GrhSig01")
        invalidFile(path, "invalid signature magic");
    const auto keys = readLittle(source, path);
    const auto phases = readLittle(source, path);
    const auto nonzero = readLittle(source, path);
    if (keys != expectedKeys)
        invalidFile(path, "signature key count does not match the graph");
    if (phases == 0 || phases > std::numeric_limits<std::size_t>::max() || nonzero > keys)
        invalidFile(path, "invalid signature dimensions");

    SignatureRows rows;
    rows.samples = static_cast<std::size_t>(phases);
    const auto rowBytes = phases / 8 + (phases % 8 != 0);
    rows.wordsPerRow = rows.samples / 64 + (rows.samples % 64 != 0);
    constexpr std::uint64_t headerBytes = 32;
    constexpr auto zeroRow = std::numeric_limits<std::uint64_t>::max();
    constexpr auto absentRow = zeroRow - 1;
    const auto rowsStart = headerBytes + keys * sizeof(std::uint64_t);
    const auto fileBytes = std::filesystem::file_size(path);
    if (fileBytes < rowsStart || (fileBytes - rowsStart) / rowBytes != nonzero ||
        (fileBytes - rowsStart) % rowBytes != 0)
        invalidFile(path, "signature file length does not match the header");
    if (nonzero + 2 > rows.words.max_size() / rows.wordsPerRow ||
        rowBytes > static_cast<std::uint64_t>(std::numeric_limits<std::streamsize>::max()))
        invalidFile(path, "signature rows are too large");

    // Ordinal zero and absent keys share the all-active fallback row. A
    // measured zero uses its own row, distinct from a missing record.
    rows.offsets.resize(expectedKeys + 1);
    auto nextOffset = rowsStart;
    std::size_t nextWord = 2 * rows.wordsPerRow;
    for (std::size_t i = 1; i < rows.offsets.size(); ++i) {
        const auto offset = readLittle(source, path);
        if (offset == zeroRow) {
            rows.offsets[i] = rows.wordsPerRow;
        } else if (offset != absentRow || !allowAbsent) {
            if (nextOffset == fileBytes || offset != nextOffset)
                invalidFile(path, "invalid signature row offset");
            rows.offsets[i] = nextWord;
            nextOffset += rowBytes;
            nextWord += rows.wordsPerRow;
        }
    }
    if (nextOffset != fileBytes)
        invalidFile(path, "unindexed signature rows");
    rows.words.resize(nextWord);
    std::fill_n(rows.words.begin(), rows.wordsPerRow, std::numeric_limits<std::uint64_t>::max());

    std::vector<unsigned char> packed(static_cast<std::size_t>(rowBytes));
    const auto tailBits = rows.samples % 64;
    for (auto first = 2 * rows.wordsPerRow; first < rows.words.size(); first += rows.wordsPerRow) {
        if (!source.read(reinterpret_cast<char*>(packed.data()), static_cast<std::streamsize>(packed.size())))
            invalidFile(path, "truncated signature row");
        for (std::size_t i = 0; i < packed.size(); ++i)
            rows.words[first + i / 8] |= static_cast<std::uint64_t>(packed[i]) << (8 * (i % 8));
        if (tailBits && rows.words[first + rows.wordsPerRow - 1] >> tailBits)
            invalidFile(path, "nonzero signature padding bits");
    }
    return rows;
}

std::size_t count(BitView bits) noexcept
{
    if (bits.samples == 0)
        return 1;
    return countWords(bits.samples, [&](std::size_t i) { return bits.words[i]; });
}

std::size_t countOr(BitView lhs, BitView rhs) noexcept
{
    assert(lhs.samples == rhs.samples);
    if (lhs.samples == 0)
        return 1;
    return countWords(lhs.samples, [&](std::size_t i) { return lhs.words[i] | rhs.words[i]; });
}

std::size_t countAndNot(BitView lhs, BitView rhs) noexcept
{
    assert(lhs.samples == rhs.samples);
    return countWords(lhs.samples, [&](std::size_t i) { return lhs.words[i] & ~rhs.words[i]; });
}

std::size_t countAnd(BitView lhs, BitView rhs) noexcept
{
    assert(lhs.samples == rhs.samples);
    if (lhs.samples == 0)
        return 1;
    return countWords(lhs.samples, [&](std::size_t i) { return lhs.words[i] & rhs.words[i]; });
}

double frequency(std::size_t activeCycles, std::size_t samples) noexcept
{
    return static_cast<double>(activeCycles) / static_cast<double>(samples == 0 ? 1 : samples);
}

Model Model::load(const core::Graph& graph, const std::filesystem::path& samplePrefix)
{
    const auto pathFor = [&](std::string_view suffix) {
        auto path = samplePrefix;
        path += suffix;
        return path;
    };
    const auto valueCount = graph.values().size();
    const auto operationCount = graph.operations().size();
    auto data = std::make_shared<Data>();
    data->graph = graph.id();
    data->source = ModelSource::Profile;
    data->guideUse = GuideUse::Full;
    data->profilePrefix = samplePrefix;
    data->profileOperations = operationCount;
    data->changed = SignatureRows::load(pathFor(".signatures.bin"), valueCount, false);
    data->needed = SignatureRows::load(pathFor(".need.signatures.bin"), operationCount, false);
    data->conditions = SignatureRows::load(pathFor(".tru.signatures.bin"), valueCount, true);
    if (data->changed.samples != data->needed.samples || data->changed.samples != data->conditions.samples)
        invalidFile(samplePrefix, "change, need, and truth signatures have different phase counts");
    const auto sizePath = pathFor(".size.tsv");
    data->sizes = readSizes(sizePath);
    data->values.slots.reserve(valueCount + 1);
    data->valIsConst.resize(valueCount + 1, 0);
    data->valHasRecord.resize(valueCount + 1, 0);
    core::detail::forEachSerializedValue(graph, [&](std::uint32_t ordinal, auto id) {
        data->values.add(ordinal, id);
        data->valHasRecord[ordinal] = 1;
        if (const auto def = graph.valueDef(id); def && graph.opKind(def) == grh::op::constant)
            data->valIsConst[ordinal] = 1;
    });
    data->operations.slots.reserve(operationCount + 1);
    data->operationSizes.resize(operationCount + 1, 1);
    data->opHasRecord.resize(operationCount + 1, 0);
    core::detail::forEachSerializedOperation(graph, [&](std::uint32_t ordinal, auto id) {
        data->operations.add(ordinal, id);
        data->opHasRecord[ordinal] = 1;
        const auto kind = graph.opKind(id);
        const auto width = emissionSizeWidth(graph, id);
        const auto found = data->sizes.find({kind, width});
        if (found != data->sizes.end())
            data->operationSizes[ordinal] = found->second;
        else if (estimateEmissionSize(kind, width))
            invalidFile(sizePath, "size table is missing a supported kind and width");
    });
    Model model;
    model.data_ = std::move(data);
    return model;
}

Model buildPredefinedModel(const core::Graph& graph)
{
    auto data = std::make_shared<Model::Data>();
    data->graph = graph.id();
    data->source = ModelSource::Predefined;
    data->guideUse = GuideUse::Full;
    const auto valueCount = graph.values().size();
    const auto operationCount = graph.operations().size();
    data->values.slots.reserve(valueCount + 1);
    data->valIsConst.resize(valueCount + 1, 0);
    data->valHasRecord.resize(valueCount + 1, 0);
    data->operations.slots.reserve(operationCount + 1);
    data->operationSizes.resize(operationCount + 1, 1);
    data->opHasRecord.resize(operationCount + 1, 0);
    core::detail::forEachSerializedValue(graph, [&](std::uint32_t ordinal, core::ValueId value) {
        data->values.add(ordinal, value);
        data->valHasRecord[ordinal] = 1;
        if (const auto def = graph.valueDef(value); def && graph.opKind(def) == grh::op::constant)
            data->valIsConst[ordinal] = 1;
    });
    core::detail::forEachSerializedOperation(graph, [&](std::uint32_t ordinal, core::OperationId operation) {
        data->operations.add(ordinal, operation);
        data->opHasRecord[ordinal] = 1;
        const auto kind = graph.opKind(operation);
        const auto width = emissionSizeWidth(graph, operation);
        if (const auto size = estimateEmissionSize(kind, width)) {
            data->operationSizes[ordinal] = *size;
            data->sizes.try_emplace({kind, width}, *size);
        }
    });

    const auto valueId = [&](core::ValueId value) { return data->values.find(data->graph, value); };
    const auto opId = [&](core::OperationId op) { return data->operations.find(data->graph, op); };
    std::vector<Word> truth(valueCount + 1, active);
    std::vector<Word> changed(valueCount + 1, active);
    ResetPorts resets;
    const auto seedPort = [&](core::ValueId value, const std::string& name) {
        const auto kind = classifyPort(graph, value, name);
        const auto [condition, change] = portRecords(kind);
        truth[valueId(value)] = condition;
        changed[valueId(value)] = change;
        if (kind == PortClass::Reset || kind == PortClass::ResetLow)
            resets.try_emplace(value, kind);
    };
    for (const auto& port : graph.inputPorts())
        seedPort(port.value, port.name);
    for (const auto& port : graph.inoutPorts())
        seedPort(port.in, port.name);

    // Truth classes depend on the graph's expressions, not on propagated
    // changes. This permits a state to appear in its own write enable.
    const auto ordered = partition::topologicalOperations(graph);
    std::vector<Word> states(operationCount + 1);
    for (const auto operation : ordered) {
        const auto results = graph.opResults(operation);
        if (!results.empty()) {
            const auto bits = operationTruth(graph, operation, truth, data->values, resets);
            for (const auto result : results)
                truth[valueId(result)] = bits;
        }
        const auto kind = graph.opKind(operation);
        if (!sim::isWriter(kind))
            continue;
        const auto state = opId(sim::writerTarget(graph, operation));
        const auto write = predefinedWriteChanges(graph, operation, [&](auto v) { return truth[valueId(v)]; });
        if (const auto overlap = states[state] & write)
            data->overlappingWrites[state] |= overlap;
        states[state] |= write;
    }
    data->conditions = SignatureRows::singleWords(conditionRecords(graph, truth, data->values));

    std::vector<Word> needed(operationCount + 1);
    needed[0] = active;
    for (const auto operation : ordered) {
        Word need = 0;
        for (const auto operand : graph.opOperands(operation))
            need |= changed[valueId(operand)];
        needed[opId(operation)] = need;
        Word change = need;
        if (partition::isRead(graph.opKind(operation))) {
            const auto target = partition::stateDeclaration(graph, operation);
            change |= target ? states[opId(target)] : active;
        }
        for (const auto result : graph.opResults(operation))
            changed[valueId(result)] = change;
    }
    data->changed = SignatureRows::singleWords(std::move(changed));
    data->needed = SignatureRows::singleWords(std::move(needed));
    data->predefinedStateChanges = std::move(states);
    Model model;
    model.data_ = std::move(data);
    return model;
}

void foldEventNeeds(Model& model, const core::Graph& graph, const partition::EventAnalysis& events,
                    std::span<const core::OperationId> compute, ClusterEvents clusters)
{
    if (!model.sampleCount())
        return;
    const auto& data = *model.data_;
    const auto phases = data.needed.samples;
    const auto words = data.needed.wordsPerRow;
    const auto chunks = !data.explicitWindowChunks.empty()
        ? data.explicitWindowChunks
        : windowWords(data.profilePrefix, phases);
    const auto domains = clusters.domains.empty() ? events.domains() : clusters.domains;
    if (!clusters.byComputeUnit.empty() && clusters.byComputeUnit.size() != compute.size())
        throw std::invalid_argument("Mismatched event-guide compute units and cluster domains");
    std::vector<Word> hitRows(domains.size() * words);
    for (partition::EventId event = partition::topEvent; event < domains.size(); ++event) {
        auto row = std::span(hitRows).subspan(event * words, words);
        if (event == partition::topEvent) {
            std::ranges::fill(row, active);
            continue;
        }
        for (const auto detector : domains[event].detectors) {
            const auto pulse = model.tru(graph.opResults(detector).front());
            for (std::size_t i = 0; i < words; ++i)
                row[i] |= pulse.words[i];
        }
    }

    auto folded = std::make_shared<Model::EventNeeds>();
    folded->foldId = gNextFoldId.fetch_add(1, std::memory_order_relaxed);
    auto& rows = folded->rows;
    rows.samples = phases;
    rows.wordsPerRow = words;
    rows.offsets.resize(data.needed.offsets.size(), Model::EventNeeds::unchanged);
    rows.words.resize(words); // Shared all-zero row.
    std::optional<SignatureRows> recordedStates;
    std::unordered_map<std::uint32_t, std::size_t> profileWriters;
    if (data.source == ModelSource::Profile || data.source == ModelSource::BoolDiff) {
        for (const auto op : graph.operations()) {
            if (sim::isWriter(graph.opKind(op)))
                ++profileWriters[data.operations.find(data.graph, sim::writerTarget(graph, op))];
        }
    }
    std::vector<Word> result(words);
    std::vector<Word> operandChanges(words);
    for (std::size_t unit = 0; unit < compute.size(); ++unit) {
        const auto op = compute[unit];
        const auto* annotation = events.find(op);
        if (!annotation)
            throw std::invalid_argument("Missing guide event for " + graph.operationDisplayName(op));
        const auto id = data.operations.find(data.graph, op);
        if (!id)
            throw std::invalid_argument("Missing guide record for " + graph.operationDisplayName(op));
        const auto own = annotation->selfEvent ? annotation->selfEvent : annotation->userEvent;
        const auto event = clusters.byComputeUnit.empty() ? own : clusters.byComputeUnit[unit];
        if (event >= domains.size())
            throw std::invalid_argument("Invalid event-guide cluster domain");
        if (event == partition::emptyEvent) {
            rows.offsets[id] = 0;
            continue;
        }
        const auto kind = graph.opKind(op);
        const auto raw = data.needed.view(id);
        auto base = raw;
        if (partition::isEvent(kind) && kind != sim::op::latchWritePort) {
            // The fire operand controls eligibility; only data uses can notify the box.
            std::ranges::fill(operandChanges, Word{0});
            for (const auto value : partition::activityOperands(graph, op)) {
                const auto changed = model.chg(value);
                for (std::size_t i = 0; i < words; ++i)
                    operandChanges[i] |= changed.words[i];
            }
            base = {operandChanges, phases};
        } else if (partition::isInputSample(graph, op)) {
            base = {std::span(hitRows).subspan(partition::topEvent * words, words), phases};
        }
        const bool read = partition::isRead(kind);
        BitView stateChanges;
        Word syntheticChange = 0;
        if (read || sim::isWriter(kind)) {
            const auto state = data.operations.find(data.graph, partition::stateDeclaration(graph, op));
            switch (data.source) {
            case ModelSource::Predefined: {
                syntheticChange = data.predefinedStateChanges[state];
                if (!read) {
                    const auto ownWrite = predefinedWriteChanges(graph, op, [&](auto v) { return model.tru(v).words[0]; });
                    const auto overlap = data.overlappingWrites.find(state);
                    const auto others = overlap == data.overlappingWrites.end() ? 0 : overlap->second;
                    syntheticChange &= ~ownWrite | others;
                }
                stateChanges = {std::span(&syntheticChange, 1), phases};
                break;
            }
            case ModelSource::Profile: {
                if (!recordedStates) {
                    auto path = data.profilePrefix;
                    path += ".state.signatures.bin";
                    if (!std::filesystem::exists(path))
                        invalidFile(path, "replay the profile to record per-state changes for event-guided state accesses");
                    recordedStates = SignatureRows::load(path, data.profileOperations, true);
                    if (recordedStates->samples != phases)
                        invalidFile(path, "state and need signatures have different phase counts");
                }
                if (read || profileWriters.at(state) > 1)
                    stateChanges = recordedStates->view(state);
                break;
            }
            case ModelSource::BoolDiff: {
                if (state < data.boolDiffStateChanges.offsets.size() &&
                    (read || (profileWriters.count(state) && profileWriters.at(state) > 1)))
                    stateChanges = data.boolDiffStateChanges.view(state);
                break;
            }
            case ModelSource::Empty:
                break;
            }
        } else if (event == partition::topEvent && base.words.data() == raw.words.data()) {
            continue;
        }
        BitView condition;
        if (annotation->selfEvent > partition::topEvent && partition::isEdgeDrivenCall(graph, op))
            condition = model.tru(graph.opOperands(op)[1]);
        const auto hits = std::span(hitRows).subspan(event * words, words);
        foldWords(result, chunks, hits, base, stateChanges, read && event != partition::topEvent, condition);
        if (std::ranges::equal(result, raw.words))
            continue;
        if (std::ranges::all_of(result, [](Word word) { return word == 0; })) {
            rows.offsets[id] = 0;
        } else {
            rows.offsets[id] = rows.words.size();
            rows.words.insert(rows.words.end(), result.begin(), result.end());
        }
    }
    model.eventNeeds_ = std::move(folded);
}

void inheritClonedRecords(Model& model, core::OperationId original, core::OperationId clone,
                          core::ValueId originalResult, core::ValueId cloneResult)
{
    if (!model.data_)
        return;
    if (model.data_.use_count() > 1)
        model.data_ = std::make_shared<Model::Data>(*model.data_);
    auto& data = *model.data_;
    const auto originalOp = data.operations.find(data.graph, original);
    const auto newOpOrdinal = static_cast<std::uint32_t>(data.needed.offsets.size());
    data.operations.add(newOpOrdinal, clone);
    data.operationSizes.push_back(data.operationSizes[originalOp]);
    data.needed.offsets.push_back(data.needed.offsets[originalOp]);
    if (!data.boolDiffOpFolded.offsets.empty())
        data.boolDiffOpFolded.offsets.push_back(data.boolDiffOpFolded.offsets[originalOp]);
    if (!data.opWakeBlend.empty())
        data.opWakeBlend.push_back(data.opWakeBlend[originalOp]);
    if (!data.opWakeMax.empty())
        data.opWakeMax.push_back(data.opWakeMax[originalOp]);
    if (!data.opFalseWake.empty())
        data.opFalseWake.push_back(data.opFalseWake[originalOp]);
    if (!data.opHasRecord.empty())
        data.opHasRecord.push_back(data.opHasRecord[originalOp]);
    if (!data.opZen4BodyTicks.empty())
        data.opZen4BodyTicks.push_back(data.opZen4BodyTicks[originalOp]);
    if (!data.opModeled.empty())
        data.opModeled.push_back(data.opModeled[originalOp]);
    if (!data.opIsEventOp.empty())
        data.opIsEventOp.push_back(data.opIsEventOp[originalOp]);
    if (!data.opIsGatherRead.empty())
        data.opIsGatherRead.push_back(data.opIsGatherRead[originalOp]);
    if (!data.opIsExternal.empty())
        data.opIsExternal.push_back(data.opIsExternal[originalOp]);
    if (!data.opCalMultiplier.empty())
        data.opCalMultiplier.push_back(data.opCalMultiplier[originalOp]);
    if (!data.opCalConfidence.empty())
        data.opCalConfidence.push_back(data.opCalConfidence[originalOp]);
    if (!data.portableOpRow.empty())
        data.portableOpRow.push_back(Model::Data::noScenarioRow);
    // P0.18: cloning may place the replica into a different event domain or guard path;
    // invalidate cached portable scenarios & bump the semantic cost epoch.
    data.portableDirty = true;
    ++data.costEpoch.semanticEpoch;
    if (!data.opRdtscRoot.empty()) {
        const auto root = (originalOp < data.opRdtscRoot.size()) ? data.opRdtscRoot[originalOp] : originalOp;
        if (!data.opRdtscTicks.empty())
            data.opRdtscTicks.push_back(0.0f);
        data.opRdtscRoot.push_back(root);
        data.opRdtscCloneCount.push_back(1);
        if (root < data.opRdtscCloneCount.size())
            ++data.opRdtscCloneCount[root];
    }

    if (originalResult && cloneResult) {
        const auto originalValue = data.values.find(data.graph, originalResult);
        const auto newValueOrdinal = static_cast<std::uint32_t>(data.changed.offsets.size());
        data.values.add(newValueOrdinal, cloneResult);
        data.changed.offsets.push_back(data.changed.offsets[originalValue]);
        data.conditions.offsets.push_back(data.conditions.offsets[originalValue]);
        if (!data.valToggleBlend.empty())
            data.valToggleBlend.push_back(data.valToggleBlend[originalValue]);
        if (!data.valToggleMax.empty())
            data.valToggleMax.push_back(data.valToggleMax[originalValue]);
        if (!data.valTrueBlend.empty())
            data.valTrueBlend.push_back(data.valTrueBlend[originalValue]);
        if (!data.valIsConst.empty())
            data.valIsConst.push_back(data.valIsConst[originalValue]);
        if (!data.valHasRecord.empty())
            data.valHasRecord.push_back(data.valHasRecord[originalValue]);
    }
    if (model.eventNeeds_) {
        if (model.eventNeeds_.use_count() > 1)
            model.eventNeeds_ = std::make_shared<Model::EventNeeds>(*model.eventNeeds_);
        auto& offsets = model.eventNeeds_->rows.offsets;
        // P0.18: do not silently copy domain-specific folded rows into a potentially
        // different event domain; require refolding via foldEventNeeds().
        offsets.push_back(Model::EventNeeds::unchanged);
    }
}

void reserveClones(Model& model, std::size_t expectedNewOps, std::size_t expectedNewValues,
                   std::size_t maxOpIndex, std::size_t maxValueIndex)
{
    if (!model.data_)
        return;
    if (model.data_.use_count() > 1)
        model.data_ = std::make_shared<Model::Data>(*model.data_);
    auto& data = *model.data_;

    const std::size_t targetOps = data.needed.offsets.size() + expectedNewOps;
    if (maxOpIndex > 0 && maxOpIndex + 1 > data.operations.slots.capacity())
        data.operations.slots.reserve(maxOpIndex + 1);
    else if (data.operations.slots.size() + expectedNewOps > data.operations.slots.capacity())
        data.operations.slots.reserve(data.operations.slots.size() + expectedNewOps);

    data.operationSizes.reserve(targetOps);
    data.needed.offsets.reserve(targetOps);
    if (!data.boolDiffOpFolded.offsets.empty())
        data.boolDiffOpFolded.offsets.reserve(targetOps);
    if (!data.opWakeBlend.empty())
        data.opWakeBlend.reserve(targetOps);
    if (!data.opWakeMax.empty())
        data.opWakeMax.reserve(targetOps);
    if (!data.opFalseWake.empty())
        data.opFalseWake.reserve(targetOps);
    if (!data.opHasRecord.empty())
        data.opHasRecord.reserve(targetOps);
    if (!data.opZen4BodyTicks.empty())
        data.opZen4BodyTicks.reserve(targetOps);
    if (!data.opModeled.empty())
        data.opModeled.reserve(targetOps);
    if (!data.opIsEventOp.empty())
        data.opIsEventOp.reserve(targetOps);
    if (!data.opIsGatherRead.empty())
        data.opIsGatherRead.reserve(targetOps);
    if (!data.opIsExternal.empty())
        data.opIsExternal.reserve(targetOps);
    if (!data.opCalMultiplier.empty())
        data.opCalMultiplier.reserve(targetOps);
    if (!data.opCalConfidence.empty())
        data.opCalConfidence.reserve(targetOps);
    if (!data.portableOpRow.empty())
        data.portableOpRow.reserve(targetOps);
    if (!data.opRdtscRoot.empty()) {
        if (!data.opRdtscTicks.empty())
            data.opRdtscTicks.reserve(targetOps);
        data.opRdtscRoot.reserve(targetOps);
        data.opRdtscCloneCount.reserve(targetOps);
    }

    if (expectedNewValues > 0) {
        const std::size_t targetVals = data.changed.offsets.size() + expectedNewValues;
        if (maxValueIndex > 0 && maxValueIndex + 1 > data.values.slots.capacity())
            data.values.slots.reserve(maxValueIndex + 1);
        else if (data.values.slots.size() + expectedNewValues > data.values.slots.capacity())
            data.values.slots.reserve(data.values.slots.size() + expectedNewValues);
        data.changed.offsets.reserve(targetVals);
        data.conditions.offsets.reserve(targetVals);
        if (!data.valToggleBlend.empty())
            data.valToggleBlend.reserve(targetVals);
        if (!data.valToggleMax.empty())
            data.valToggleMax.reserve(targetVals);
        if (!data.valTrueBlend.empty())
            data.valTrueBlend.reserve(targetVals);
        if (!data.valIsConst.empty())
            data.valIsConst.reserve(targetVals);
        if (!data.valHasRecord.empty())
            data.valHasRecord.reserve(targetVals);
    }

    if (model.eventNeeds_) {
        if (model.eventNeeds_.use_count() > 1)
            model.eventNeeds_ = std::make_shared<Model::EventNeeds>(*model.eventNeeds_);
        model.eventNeeds_->rows.offsets.reserve(targetOps);
    }
}

void inheritClonedRecordsBatch(Model& model, std::span<const ClonedOpRecord> records)
{
    if (!model.data_ || records.empty())
        return;

    std::size_t maxOpIdx = 0;
    std::size_t maxValIdx = 0;
    std::size_t newVals = 0;
    for (const auto& rec : records) {
        if (rec.clone && rec.clone.index > maxOpIdx)
            maxOpIdx = rec.clone.index;
        if (rec.originalResult && rec.cloneResult) {
            ++newVals;
            if (rec.cloneResult.index > maxValIdx)
                maxValIdx = rec.cloneResult.index;
        }
    }
    reserveClones(model, records.size(), newVals, maxOpIdx, maxValIdx);

    auto& data = *model.data_;
    const bool hasFolded = !data.boolDiffOpFolded.offsets.empty();
    const bool hasWakeBlend = !data.opWakeBlend.empty();
    const bool hasWakeMax = !data.opWakeMax.empty();
    const bool hasFalseWake = !data.opFalseWake.empty();
    const bool hasOpRec = !data.opHasRecord.empty();
    const bool hasZen4 = !data.opZen4BodyTicks.empty();
    const bool hasModeled = !data.opModeled.empty();
    const bool hasIsEv = !data.opIsEventOp.empty();
    const bool hasIsGather = !data.opIsGatherRead.empty();
    const bool hasIsExternal = !data.opIsExternal.empty();
    const bool hasCalMult = !data.opCalMultiplier.empty();
    const bool hasCalConf = !data.opCalConfidence.empty();
    const bool hasPortableRow = !data.portableOpRow.empty();
    const bool hasRdtsc = !data.opRdtscRoot.empty();
    const bool hasRdtscTicks = !data.opRdtscTicks.empty();
    const bool hasValToggle = !data.valToggleBlend.empty();
    const bool hasValMax = !data.valToggleMax.empty();
    const bool hasValTrue = !data.valTrueBlend.empty();
    const bool hasValConst = !data.valIsConst.empty();
    const bool hasValRec = !data.valHasRecord.empty();
    auto* evOffsets = model.eventNeeds_ ? &model.eventNeeds_->rows.offsets : nullptr;

    for (const auto& rec : records) {
        if (!rec.clone)
            continue;
        const auto originalOp = data.operations.find(data.graph, rec.original);
        const auto newOpOrdinal = static_cast<std::uint32_t>(data.needed.offsets.size());
        data.operations.add(newOpOrdinal, rec.clone);
        data.operationSizes.push_back(data.operationSizes[originalOp]);
        data.needed.offsets.push_back(data.needed.offsets[originalOp]);
        if (hasFolded)
            data.boolDiffOpFolded.offsets.push_back(data.boolDiffOpFolded.offsets[originalOp]);
        if (hasWakeBlend)
            data.opWakeBlend.push_back(data.opWakeBlend[originalOp]);
        if (hasWakeMax)
            data.opWakeMax.push_back(data.opWakeMax[originalOp]);
        if (hasFalseWake)
            data.opFalseWake.push_back(data.opFalseWake[originalOp]);
        if (hasOpRec)
            data.opHasRecord.push_back(data.opHasRecord[originalOp]);
        if (hasZen4)
            data.opZen4BodyTicks.push_back(data.opZen4BodyTicks[originalOp]);
        if (hasModeled)
            data.opModeled.push_back(data.opModeled[originalOp]);
        if (hasIsEv)
            data.opIsEventOp.push_back(data.opIsEventOp[originalOp]);
        if (hasIsGather)
            data.opIsGatherRead.push_back(data.opIsGatherRead[originalOp]);
        if (hasIsExternal)
            data.opIsExternal.push_back(data.opIsExternal[originalOp]);
        if (hasCalMult)
            data.opCalMultiplier.push_back(data.opCalMultiplier[originalOp]);
        if (hasCalConf)
            data.opCalConfidence.push_back(data.opCalConfidence[originalOp]);
        if (hasPortableRow) {
            // Pure combinational replicas share identical raw/pre-fold scenario activity with
            // their original op; refreshPortableScenarios() can still refold after eventNeeds_.
            data.portableOpRow.push_back(
                originalOp < data.portableOpRow.size() ? data.portableOpRow[originalOp] : Model::Data::noScenarioRow);
        }
        if (hasRdtsc) {
            const auto root = (originalOp < data.opRdtscRoot.size()) ? data.opRdtscRoot[originalOp] : originalOp;
            if (hasRdtscTicks)
                data.opRdtscTicks.push_back(0.0f);
            data.opRdtscRoot.push_back(root);
            data.opRdtscCloneCount.push_back(1);
            if (root < data.opRdtscCloneCount.size())
                ++data.opRdtscCloneCount[root];
        }
        if (rec.originalResult && rec.cloneResult) {
            const auto originalValue = data.values.find(data.graph, rec.originalResult);
            const auto newValueOrdinal = static_cast<std::uint32_t>(data.changed.offsets.size());
            data.values.add(newValueOrdinal, rec.cloneResult);
            data.changed.offsets.push_back(data.changed.offsets[originalValue]);
            data.conditions.offsets.push_back(data.conditions.offsets[originalValue]);
            if (hasValToggle)
                data.valToggleBlend.push_back(data.valToggleBlend[originalValue]);
            if (hasValMax)
                data.valToggleMax.push_back(data.valToggleMax[originalValue]);
            if (hasValTrue)
                data.valTrueBlend.push_back(data.valTrueBlend[originalValue]);
            if (hasValConst)
                data.valIsConst.push_back(data.valIsConst[originalValue]);
            if (hasValRec)
                data.valHasRecord.push_back(data.valHasRecord[originalValue]);
        }
        if (evOffsets)
            evOffsets->push_back(Model::EventNeeds::unchanged);
    }

    data.portableDirty = true;
    ++data.costEpoch.semanticEpoch;
}

void invalidateEventNeeds(Model& model) noexcept
{
    model.eventNeeds_.reset();
}

ModelSource Model::source() const noexcept
{
    return data_ ? data_->source : ModelSource::Empty;
}

GuideUse Model::guideUse() const noexcept
{
    return data_ ? data_->guideUse : GuideUse::Full;
}

void Model::setGuideUse(GuideUse use)
{
    if (!data_)
        return;
    if (data_.use_count() > 1)
        data_ = std::make_shared<Data>(*data_);
    data_->guideUse = use;
}

bool Model::placementOnly() const noexcept
{
    return data_ && data_->guideUse == GuideUse::PlacementOnly;
}

Model Model::forStructuralPacking() const noexcept
{
    return placementOnly() ? Model{} : *this;
}

bool Model::supportsCloneInheritance() const noexcept
{
    return data_ != nullptr;
}

std::size_t Model::workloadCount() const noexcept
{
    if (!data_)
        return 0;
    return data_->workloads.empty() ? 1 : data_->workloads.size();
}

std::array<double, 4> Model::workloadWeights() const noexcept
{
    std::array<double, 4> out{};
    if (!data_) {
        out[0] = 1.0;
        return out;
    }
    if (data_->workloads.empty()) {
        out[0] = 1.0;
        return out;
    }
    const std::size_t nW = std::min<std::size_t>(4, data_->workloads.size());
    double sum = 0.0;
    for (std::size_t k = 0; k < nW; ++k) {
        out[k] = std::max(0.0, data_->workloads[k].weight);
        sum += out[k];
    }
    if (sum > 0.0) {
        for (std::size_t k = 0; k < nW; ++k)
            out[k] /= sum;
    } else {
        for (std::size_t k = 0; k < nW; ++k)
            out[k] = 1.0 / static_cast<double>(nW);
    }
    return out;
}

NodeWorkloadActivity Model::nodeWorkloadActivity(std::span<const core::OperationId> members) const noexcept
{
    NodeWorkloadActivity out;
    if (!data_ || members.empty())
        return out;

    const std::size_t words = data_->needed.wordsPerRow;
    const std::size_t samples = data_->needed.samples;
    if (words == 0 || samples == 0) {
        const auto s = summarizeNode(1, members);
        out.workloadCount = 1;
        out.perWorkload[0] = std::clamp(s.wakeBlend, 0.0, 1.0);
        out.minWorkload = out.perWorkload[0];
        out.blend = out.perWorkload[0];
        return out;
    }

    std::array<Word, 128> stackEv{};
    std::array<Word, 128> stackComb{};
    std::vector<Word> heapEv;
    std::vector<Word> heapComb;
    Word* evAcc = stackEv.data();
    Word* combAcc = stackComb.data();
    if (words > stackEv.size()) {
        heapEv.assign(words, 0);
        heapComb.assign(words, 0);
        evAcc = heapEv.data();
        combAcc = heapComb.data();
    } else {
        std::fill_n(evAcc, words, Word{0});
        std::fill_n(combAcc, words, Word{0});
    }

    const EventNeeds* curEventNeeds = eventNeeds_.get();
    bool anyKnown = false;
    for (const auto op : members) {
        const auto id = data_->operations.find(data_->graph, op);
        const auto bv = foldedNeed(op);
        if (bv.words.empty())
            continue;
        anyKnown = true;
        const bool fromEventNeeds = (curEventNeeds && id < curEventNeeds->rows.offsets.size() &&
                                     curEventNeeds->rows.offsets[id] != EventNeeds::unchanged);
        const bool isEv = fromEventNeeds || (id < data_->opIsEventOp.size() && data_->opIsEventOp[id] != 0);
        Word* dst = isEv ? evAcc : combAcc;
        const std::size_t nW = std::min(words, bv.words.size());
        for (std::size_t w = 0; w < nW; ++w)
            dst[w] |= bv.words[w];
    }
    if (!anyKnown) {
        const auto s = summarizeNode(1, members);
        out.workloadCount = 1;
        out.perWorkload[0] = std::clamp(s.wakeBlend, 0.0, 1.0);
        out.minWorkload = out.perWorkload[0];
        out.blend = out.perWorkload[0];
        return out;
    }

    // Evaluate per-workload activity strictly on dominant rising clock phases (matching Mode::Fast!)
    // when available, falling back to validTransWords otherwise so 100%-active posedge nodes report 1.00.
    // Phase-6 P6A: Post-NBA state updates take effect in scPlanesPre on the falling edge following a
    // rising clock edge, so pre-fold registerReadPort & register-driven combinational cones carry
    // pending falling-edge transitions forward onto risingPhaseWords (exact posedge-gated execution!).
    const bool hasRisingMask = (data_->risingPhaseWords.size() >= words);
    const bool hasValidMask = (data_->validTransWords.size() >= words);
    if (!data_->workloads.empty()) {
        const std::size_t nWl = std::min<std::size_t>(4, data_->workloads.size());
        out.workloadCount = static_cast<std::uint32_t>(nWl);
        double minP = 1.0;
        double blendP = 0.0;
        double wSum = 0.0;
        for (std::size_t k = 0; k < nWl; ++k) {
            const auto& wl = data_->workloads[k];
            const std::size_t wEnd = std::min(words, wl.wordBegin + wl.wordCount);
            const bool useRising = hasRisingMask && (wl.validRising > 0);
            std::size_t hits = 0;
            std::size_t denom = 0;
            for (std::size_t wi = wl.wordBegin; wi < wEnd; ++wi) {
                const Word mask = useRising ? data_->risingPhaseWords[wi]
                                : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                Word combW = combAcc[wi];
                if (useRising && mask != 0 && combW != 0) {
                    const Word validW = hasValidMask ? data_->validTransWords[wi] : allActiveWord;
                    combW &= validW;
                    const Word missed = ~mask;
                    combW = mask & (combW | (missed + (combW & missed)));
                }
                const Word actW = (evAcc[wi] | combW) & mask;
                hits += static_cast<std::size_t>(std::popcount(actW));
                denom += static_cast<std::size_t>(std::popcount(mask));
            }
            if (!useRising && !hasValidMask && wl.validTransitions > 0)
                denom = wl.validTransitions;
            const double pk = (denom > 0)
                ? std::clamp(static_cast<double>(hits) / static_cast<double>(denom), 0.0, 1.0)
                : 0.0;
            out.perWorkload[k] = pk;
            if (pk < minP)
                minP = pk;
            blendP += wl.weight * pk;
            wSum += wl.weight;
        }
        out.minWorkload = minP;
        out.blend = (wSum > 0.0) ? std::clamp(blendP / wSum, 0.0, 1.0) : minP;
        return out;
    }

    for (std::size_t w = 0; w < words; ++w)
        evAcc[w] |= combAcc[w];
    const std::size_t hits = count(BitView{std::span<const Word>(evAcc, words), samples});
    const double p = std::clamp(static_cast<double>(hits) / static_cast<double>(samples), 0.0, 1.0);
    out.workloadCount = 1;
    out.perWorkload[0] = p;
    out.minWorkload = p;
    out.blend = p;
    return out;
}

namespace {
// Phase-5 P5A: Amortized 1-byte active_[i] scan cost per dead slot (1 tick / 8 slots = 0.125 ticks).
// Eliminates the 8x dead-supernode phantom inflation that packed 2 full CCDs (C2, C3) with dead code!
constexpr double kDeadNodeIdleTicks = 0.125;

// Phase-5b: Linear Zen-4 op cost basis without artificial mega-node inflation
// (P5D memcpy DPI packing + P5E AVX-512 array-loop synthesis already shrank monolithic mega-nodes 74%-98.6%!).
template <typename DataT>
double megaNodeBodyScale(const DataT&, std::span<const core::OperationId>) noexcept
{
    return 1.0;
}
} // namespace

std::array<double, 4> Model::nodeWorkloadMeanTicks(std::uint64_t staticCost,
                                                   std::span<const core::OperationId> members,
                                                   cost::ExecutionMode mode) const noexcept
{
    std::array<double, 4> out{};
    const auto dfStats = predictedNodeDurationStats(staticCost, members, cost::ExecutionMode::DirectFastPure);
    const double bodyTicks = std::max(0.0, dfStats.meanTicks);
    if (!data_ || data_->workloads.empty()) {
        if (mode == cost::ExecutionMode::DirectFastPure) {
            out[0] = bodyTicks;
            return out;
        }
        const auto wlAct = nodeWorkloadActivity(members);
        const double dispatch = data_ ? data_->hwPriors.dispatchStepTicks : 4.0;
        const double pk = std::clamp(wlAct.blend, 0.0, 1.0);
        out[0] = pk * (bodyTicks + dispatch) + (1.0 - pk) * kDeadNodeIdleTicks;
        return out;
    }
    const std::size_t nWl = std::min<std::size_t>(4, data_->workloads.size());
    const auto wlW = workloadWeights();
    if (mode == cost::ExecutionMode::DirectFastPure) {
        for (std::size_t k = 0; k < nWl; ++k)
            out[k] = bodyTicks;
        if (nWl < 4)
            out[nWl] = bodyTicks;
        return out;
    }

    // Phase-6 P6A: Check if this supernode packs multiple individually-guarded event ops
    // (e.g., 320..3073 registerWriteArrayPort ops with independent if(en) guards inside one box).
    // Charging p_union * sum(all 1600 writers) over-predicts array-writer supernodes by 50x-200x!
    std::size_t evOpCount = 0;
    double combBodyTicks = 0.0;
    if (!data_->opIsEventOp.empty()) {
        for (const auto op : members) {
            const auto id = data_->operations.find(data_->graph, op);
            if (!id)
                continue;
            const double ot = calibratedBodyTicks(op);
            if (id < data_->opIsEventOp.size() && data_->opIsEventOp[id])
                ++evOpCount;
            else
                combBodyTicks += ot;
        }
    }

    const auto wlAct = nodeWorkloadActivity(members);
    const double dispatch = data_->hwPriors.dispatchStepTicks;

    if (evOpCount >= 2 && data_->needed.wordsPerRow > 0) {
        std::array<double, 4> evExecPerWl{};
        const std::size_t words = data_->needed.wordsPerRow;
        const bool hasRisingMask = (data_->risingPhaseWords.size() >= words);
        const bool hasValidMask = (data_->validTransWords.size() >= words);
        std::array<std::size_t, 4> wlDenom{};
        for (std::size_t k = 0; k < nWl; ++k) {
            const auto& wl = data_->workloads[k];
            const std::size_t wEnd = std::min(words, wl.wordBegin + wl.wordCount);
            const bool useRising = hasRisingMask && (wl.validRising > 0);
            std::size_t d = 0;
            for (std::size_t wi = wl.wordBegin; wi < wEnd; ++wi) {
                const Word mask = useRising ? data_->risingPhaseWords[wi]
                                : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                d += static_cast<std::size_t>(std::popcount(mask));
            }
            if (!useRising && !hasValidMask && wl.validTransitions > 0)
                d = wl.validTransitions;
            wlDenom[k] = d;
        }
        for (const auto op : members) {
            const auto id = data_->operations.find(data_->graph, op);
            if (!id || id >= data_->opIsEventOp.size() || !data_->opIsEventOp[id])
                continue;
            const double ot = calibratedBodyTicks(op);
            const auto bv = foldedNeed(op);
            if (bv.words.empty())
                continue;
            for (std::size_t k = 0; k < nWl; ++k) {
                if (wlDenom[k] == 0)
                    continue;
                const auto& wl = data_->workloads[k];
                const std::size_t wEnd = std::min(std::min(words, bv.words.size()), wl.wordBegin + wl.wordCount);
                const bool useRising = hasRisingMask && (wl.validRising > 0);
                std::size_t hits = 0;
                for (std::size_t wi = wl.wordBegin; wi < wEnd; ++wi) {
                    const Word mask = useRising ? data_->risingPhaseWords[wi]
                                    : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                    hits += static_cast<std::size_t>(std::popcount(bv.words[wi] & mask));
                }
                const double pOp = std::clamp(static_cast<double>(hits) / static_cast<double>(wlDenom[k]), 0.0, 1.0);
                // Charge full opTicks only when this writer fires, plus 0.4 ticks for its enable guard check.
                evExecPerWl[k] += pOp * ot + std::max(0.0, wlAct.perWorkload[k] - pOp) * 0.4;
            }
        }
        double blendSum = 0.0;
        for (std::size_t k = 0; k < nWl; ++k) {
            const double pk = wlAct.perWorkload[k];
            out[k] = pk * (combBodyTicks + dispatch) + evExecPerWl[k] + (1.0 - pk) * kDeadNodeIdleTicks;
            blendSum += wlW[k] * out[k];
        }
        if (nWl < 4)
            out[nWl] = blendSum;
        return out;
    }

    double blendSum = 0.0;
    for (std::size_t k = 0; k < nWl; ++k) {
        const double pk = wlAct.perWorkload[k];
        // Pure linear expected ticks on workload k with exact 0.125-tick idle byte scan floor (NO phantom dead bloat!).
        out[k] = pk * (bodyTicks + dispatch) + (1.0 - pk) * kDeadNodeIdleTicks;
        blendSum += wlW[k] * out[k];
    }
    if (nWl < 4)
        out[nWl] = blendSum;
    return out;
}

std::size_t Model::sampleCount() const noexcept
{
    return data_ ? data_->changed.samples : 0;
}

BitView Model::chg(core::ValueId value) const noexcept
{
    return data_ ? data_->changed.view(data_->values.find(data_->graph, value)) : BitView{};
}

BitView Model::need(core::OperationId operation) const noexcept
{
    if (!data_)
        return {};
    const auto id = data_->operations.find(data_->graph, operation);
    if (eventNeeds_ && id < eventNeeds_->rows.offsets.size() &&
        eventNeeds_->rows.offsets[id] != EventNeeds::unchanged)
        return eventNeeds_->rows.view(id);
    return data_->needed.view(id);
}

BitView Model::tru(core::ValueId condition) const noexcept
{
    return data_ ? data_->conditions.view(data_->values.find(data_->graph, condition)) : BitView{};
}

std::size_t Model::size(core::OperationId operation) const noexcept
{
    return data_ ? data_->operationSizes[data_->operations.find(data_->graph, operation)] : 1;
}

std::size_t Model::size(core::OperationKind kind, std::size_t width) const noexcept
{
    if (data_) {
        const auto found = data_->sizes.find({kind, width});
        if (found != data_->sizes.end())
            return found->second;
    }
    return 1;
}

double Model::executionFrequency(core::OperationId operation) const noexcept
{
    return frequency(count(need(operation)), sampleCount());
}

double Model::mergedWakeFrequency(core::OperationId lhs, core::OperationId rhs) const noexcept
{
    return frequency(countOr(need(lhs), need(rhs)), sampleCount());
}

std::size_t Model::companionCycles(core::OperationId wake, core::OperationId companion) const noexcept
{
    return countAndNot(need(wake), need(companion));
}

double Model::guardedExecutionFrequency(core::OperationId operation, core::ValueId condition) const noexcept
{
    return frequency(countAnd(need(operation), tru(condition)), sampleCount());
}

bool Model::hasValueRecord(core::ValueId value) const noexcept
{
    if (!data_)
        return false;
    const auto id = data_->values.find(data_->graph, value);
    return id != 0 && id < data_->valHasRecord.size() && data_->valHasRecord[id] != 0;
}

bool Model::hasOperationRecord(core::OperationId operation) const noexcept
{
    if (!data_)
        return false;
    const auto id = data_->operations.find(data_->graph, operation);
    return id != 0 && id < data_->opHasRecord.size() && data_->opHasRecord[id] != 0;
}

bool Model::isConstantValue(core::ValueId value) const noexcept
{
    if (!data_)
        return false;
    const auto id = data_->values.find(data_->graph, value);
    return id != 0 && id < data_->valIsConst.size() && data_->valIsConst[id] != 0;
}

double Model::toggleProb(core::ValueId value) const noexcept
{
    if (!data_)
        return 1.0;
    const auto id = data_->values.find(data_->graph, value);
    if (!id)
        return 1.0;
    if (data_->source == ModelSource::BoolDiff && id < data_->valToggleBlend.size())
        return static_cast<double>(data_->valToggleBlend[id]);
    return frequency(count(chg(value)), sampleCount());
}

double Model::maxToggleProb(core::ValueId value) const noexcept
{
    if (!data_)
        return 1.0;
    const auto id = data_->values.find(data_->graph, value);
    if (!id)
        return 1.0;
    if (data_->source == ModelSource::BoolDiff && id < data_->valToggleMax.size())
        return static_cast<double>(data_->valToggleMax[id]);
    return toggleProb(value);
}

double Model::robustToggleProb(core::ValueId value) const noexcept
{
    if (!data_)
        return 1.0;
    const double alpha = data_->robustBlendWeight;
    return alpha * toggleProb(value) + (1.0 - alpha) * maxToggleProb(value);
}

double Model::trueProb(core::ValueId value) const noexcept
{
    if (!data_)
        return 1.0;
    const auto id = data_->values.find(data_->graph, value);
    if (!id)
        return 1.0;
    if (data_->source == ModelSource::BoolDiff && id < data_->valTrueBlend.size())
        return static_cast<double>(data_->valTrueBlend[id]);
    return frequency(count(tru(value)), sampleCount());
}

double Model::wakeProb(core::OperationId operation) const noexcept
{
    if (!data_)
        return 1.0;
    const auto id = data_->operations.find(data_->graph, operation);
    if (!id)
        return 1.0;
    if (data_->source == ModelSource::BoolDiff) {
        if (eventNeeds_ && id < eventNeeds_->rows.offsets.size() &&
            eventNeeds_->rows.offsets[id] != EventNeeds::unchanged)
            return weightedTransitionProb(eventNeeds_->rows.view(id).words, data_->workloads).first;
        if (id < data_->opWakeBlend.size())
            return static_cast<double>(data_->opWakeBlend[id]);
    }
    return executionFrequency(operation);
}

double Model::maxWakeProb(core::OperationId operation) const noexcept
{
    if (!data_)
        return 1.0;
    const auto id = data_->operations.find(data_->graph, operation);
    if (!id)
        return 1.0;
    if (data_->source == ModelSource::BoolDiff) {
        if (eventNeeds_ && id < eventNeeds_->rows.offsets.size() &&
            eventNeeds_->rows.offsets[id] != EventNeeds::unchanged)
            return weightedTransitionProb(eventNeeds_->rows.view(id).words, data_->workloads).second;
        if (id < data_->opWakeMax.size())
            return static_cast<double>(data_->opWakeMax[id]);
    }
    return wakeProb(operation);
}

double Model::falseWakeupProb(core::OperationId operation) const noexcept
{
    if (!data_)
        return 0.0;
    const auto id = data_->operations.find(data_->graph, operation);
    if (!id)
        return 0.0;
    if (data_->source == ModelSource::BoolDiff && id < data_->opFalseWake.size())
        return static_cast<double>(data_->opFalseWake[id]);
    return 0.0;
}

double Model::falseWakeupRate(core::OperationId operation) const noexcept
{
    const double wp = wakeProb(operation);
    if (wp <= 0.0)
        return 0.0;
    return std::clamp(falseWakeupProb(operation) / wp, 0.0, 1.0);
}

double Model::expectedOpCost(core::OperationId operation) const noexcept
{
    const double s = static_cast<double>(size(operation));
    if (!data_)
        return s;
    const double alpha = data_->robustBlendWeight;
    const double pRob = alpha * wakeProb(operation) + (1.0 - alpha) * maxWakeProb(operation);
    return s * pRob;
}

double Model::stateChangeProb(core::OperationId stateDecl) const noexcept
{
    if (!data_)
        return 1.0;
    const auto id = data_->operations.find(data_->graph, stateDecl);
    if (!id)
        return 1.0;
    if (data_->source == ModelSource::BoolDiff) {
        if (const auto it = data_->stateChangeBlend.find(id); it != data_->stateChangeBlend.end())
            return static_cast<double>(it->second);
        return 0.0;
    }
    if (data_->source == ModelSource::Predefined && id < data_->predefinedStateChanges.size())
        return static_cast<double>(std::popcount(data_->predefinedStateChanges[id])) / 64.0;
    return 1.0;
}

std::pair<double, double> Model::supernodeWakeProbs(std::span<const core::OperationId> members) const noexcept
{
    const Data* data = data_.get();
    const EventNeeds* eventNeeds = eventNeeds_.get();
    if (!data || members.empty())
        return {1.0, 1.0};
    const std::size_t words = data->needed.wordsPerRow;
    if (words == 0)
        return {1.0, 1.0};

    std::array<Word, 64> stackAcc{};
    std::vector<Word> heapAcc;
    std::span<Word> acc;
    if (words <= stackAcc.size()) {
        acc = std::span<Word>(stackAcc.data(), words);
    } else {
        heapAcc.assign(words, 0);
        acc = heapAcc;
    }

    const auto viewOp = [&](std::uint32_t id) noexcept -> BitView {
        if (eventNeeds && id < eventNeeds->rows.offsets.size() &&
            eventNeeds->rows.offsets[id] != EventNeeds::unchanged)
            return eventNeeds->rows.view(id);
        if (data->source == ModelSource::BoolDiff &&
            id < data->boolDiffOpFolded.offsets.size() &&
            data->boolDiffOpFolded.offsets[id] != Data::unchanged)
            return data->boolDiffOpFolded.view(id);
        return data->needed.view(id);
    };

    for (const auto op : members) {
        const auto id = data->operations.find(data->graph, op);
        if (!id)
            continue;
        const auto v = viewOp(id);
        for (std::size_t i = 0; i < words; ++i)
            acc[i] |= v.words[i];
    }

    if (data->source == ModelSource::BoolDiff && !data->workloads.empty())
        return weightedTransitionProb(acc, data->workloads);

    const double p = frequency(count({acc, data->needed.samples}), data->needed.samples);
    return {p, p};
}

double Model::supernodeWakeProb(std::span<const core::OperationId> members) const noexcept
{
    return supernodeWakeProbs(members).first;
}

double Model::supernodeMaxWakeProb(std::span<const core::OperationId> members) const noexcept
{
    return supernodeWakeProbs(members).second;
}

double Model::supernodeRobustWakeProb(std::span<const core::OperationId> members) const noexcept
{
    if (!data_)
        return 1.0;
    const auto [pBlend, pMax] = supernodeWakeProbs(members);
    return data_->robustBlendWeight * pBlend + (1.0 - data_->robustBlendWeight) * pMax;
}

double Model::expectedNodeCost(std::uint64_t staticCost,
                               std::span<const core::OperationId> members) const noexcept
{
    return summarizeNode(staticCost, members).expectedCost;
}

NodeActivitySummary Model::summarizeNode(std::uint64_t staticCost,
                                         std::span<const core::OperationId> members,
                                         double coldFloor) const noexcept
{
    NodeActivitySummary out;
    const double wStat = static_cast<double>(staticCost);
    if (!data_) {
        out.expectedCost = wStat;
        out.balancedWeight = std::max<std::uint64_t>(1, staticCost);
        return out;
    }
    const auto [pBlend, pMax] = supernodeWakeProbs(members);
    const double pRob = data_->robustBlendWeight * pBlend + (1.0 - data_->robustBlendWeight) * pMax;
    const double dCost = data_->dispatchCost;
    const double wEff = (wStat >= dCost) ? (dCost + (wStat - dCost) * pRob) : (wStat * pRob);
    const double eta = (coldFloor >= 0.0) ? coldFloor : data_->coldFloor;
    const double wBal = std::max(wEff, eta * wStat);
    out.wakeBlend = pBlend;
    out.wakeMax = pMax;
    out.wakeRobust = pRob;
    if (data_->hasRdtscWeights && !data_->opRdtscTicks.empty()) {
        double wMeas = 0.0;
        for (const auto op : members) {
            const auto id = data_->operations.find(data_->graph, op);
            if (id && id < data_->opRdtscRoot.size()) {
                const auto root = data_->opRdtscRoot[id];
                const double t = static_cast<double>(data_->opRdtscTicks[root]);
                if (t > 0.0) {
                    const auto cnt = std::max<std::uint32_t>(1, data_->opRdtscCloneCount[root]);
                    wMeas += t / static_cast<double>(cnt);
                }
            }
        }
        const double wEffTicks = wEff * data_->rdtscModelToTickScale;
        const double wBalTicks = wBal * data_->rdtscModelToTickScale;
        const double wTicks = (wMeas > 0.0)
            ? std::max(data_->rdtscBlend * wMeas + (1.0 - data_->rdtscBlend) * wEffTicks,
                       0.002 * wStat)
            : std::max(wBalTicks, eta * wStat);
        out.expectedCost = wTicks;
        out.balancedWeight = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::llround(wTicks)));
        return out;
    }
    out.expectedCost = wEff;
    out.balancedWeight = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::llround(wBal)));
    return out;
}

bool Model::hasRdtscWeights() const noexcept
{
    return data_ && data_->hasRdtscWeights;
}

double Model::rdtscTicks(core::OperationId operation) const noexcept
{
    if (!data_ || !data_->hasRdtscWeights)
        return 0.0;
    const auto id = data_->operations.find(data_->graph, operation);
    if (!id || id >= data_->opRdtscRoot.size())
        return 0.0;
    const auto root = data_->opRdtscRoot[id];
    const double t = static_cast<double>(data_->opRdtscTicks[root]);
    if (t <= 0.0)
        return 0.0;
    const auto cnt = std::max<std::uint32_t>(1, data_->opRdtscCloneCount[root]);
    return t / static_cast<double>(cnt);
}

RdtscLoadStats Model::loadRdtscWeights(const core::Graph& graph, const std::filesystem::path& path,
                                       double blend, bool allowCrossTopology)
{
    if (!data_)
        throw std::runtime_error("Cannot load RDTSC weights into an empty guide model");
    if (graph.id() != data_->graph)
        throw std::runtime_error("RDTSC weights graph does not match guide model graph");
    if (blend < 0.0 || blend > 1.0)
        throw std::invalid_argument("RDTSC blend must be in [0, 1]");

    std::ifstream in(path);
    if (!in)
        invalidFile(path, "cannot open RDTSC weights file");

    std::unordered_map<std::string, double> stateWeights;
    std::unordered_map<std::string, double> readStateWeights;
    std::unordered_map<std::string, double> dpiWeights;
    std::unordered_map<std::string, double> valSymWeights;
    std::unordered_map<std::uint32_t, double> valIdxWeights;

    RdtscLoadStats stats;
    TsvTopologyTag topoTag;
    std::string line;
    std::size_t lineNo = 0;
    while (std::getline(in, line)) {
        ++lineNo;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty())
            continue;
        if (line[0] == '#') {
            parseTopologyComment(line, topoTag);
            continue;
        }
        const auto t1 = line.find('\t');
        const auto t2 = (t1 == std::string::npos) ? std::string::npos : line.find('\t', t1 + 1);
        if (t1 == std::string::npos || t2 == std::string::npos)
            invalidFile(path, "invalid RDTSC TSV row at line " + std::to_string(lineNo));
        const std::string_view kind(line.data(), t1);
        const std::string_view key(line.data() + t1 + 1, t2 - t1 - 1);
        const std::string_view valStr(line.data() + t2 + 1);
        if (kind == "kind" && key == "key")
            continue;
        std::string valCopy(valStr);
        char* end = nullptr;
        const double ticks = std::strtod(valCopy.c_str(), &end);
        if (end == valCopy.c_str() || *end != '\0' || !std::isfinite(ticks) || ticks < 0.0)
            invalidFile(path, "invalid tick count at line " + std::to_string(lineNo));
        ++stats.entriesParsed;
        if (ticks == 0.0)
            continue;
        if (kind == "S") {
            stateWeights[std::string(key)] += ticks;
        } else if (kind == "R") {
            readStateWeights[std::string(key)] += ticks;
        } else if (kind == "D") {
            dpiWeights[std::string(key)] += ticks;
        } else if (kind == "V") {
            valSymWeights[std::string(key)] += ticks;
        } else if (kind == "I") {
            std::size_t idx = 0;
            if (!parseNumber(key, idx) || idx > std::numeric_limits<std::uint32_t>::max())
                invalidFile(path, "invalid value index at line " + std::to_string(lineNo));
            valIdxWeights[static_cast<std::uint32_t>(idx)] += ticks;
        } else {
            invalidFile(path, "unknown RDTSC key kind '" + std::string(kind) + "' at line " + std::to_string(lineNo));
        }
    }

    verifyTsvTopologyCompatible(path, topoTag, data_->targetTopology, allowCrossTopology);

    if (data_.use_count() > 1)
        data_ = std::make_shared<Data>(*data_);
    auto& data = *data_;
    const std::size_t numOps = data.needed.offsets.size();
    std::vector<double> opTicks(numOps, 0.0);

    // 1. Count writer operations per state symbol for exact conservation across multi-port states.
    std::unordered_map<std::string, std::size_t> stateWriterCount;
    std::vector<std::pair<std::uint32_t, std::string>> writerOps;
    if (!stateWeights.empty()) {
        for (const auto op : graph.operations()) {
            if (!sim::isWriter(graph.opKind(op)))
                continue;
            const auto target = sim::writerTarget(graph, op);
            if (!target)
                continue;
            const auto symId = graph.operationSymbol(target);
            if (!symId.valid())
                continue;
            const auto sym = graph.symbolText(symId);
            if (sym.empty())
                continue;
            const std::string symStr(sym);
            if (!stateWeights.contains(symStr))
                continue;
            const auto ord = data.operations.find(data.graph, op);
            if (!ord || ord >= numOps)
                continue;
            ++stateWriterCount[symStr];
            writerOps.emplace_back(ord, symStr);
        }
        for (const auto& [ord, symStr] : writerOps) {
            const double share = stateWeights[symStr] / static_cast<double>(stateWriterCount[symStr]);
            opTicks[ord] += share;
        }
        stats.stateMatches = stateWriterCount.size();
    }

    // 1b. Count reader operations per read-state symbol (R) for pass-invariant combinational cones.
    if (!readStateWeights.empty()) {
        std::unordered_map<std::string, std::size_t> stateReaderCount;
        std::vector<std::pair<std::uint32_t, std::string>> readerOps;
        for (const auto op : graph.operations()) {
            const auto kind = graph.opKind(op);
            if (kind != grh::op::registerReadPort && kind != grh::op::registerReadArrayPort &&
                kind != grh::op::latchReadPort)
                continue;
            const auto target = partition::stateDeclaration(graph, op);
            if (!target)
                continue;
            const auto symId = graph.operationSymbol(target);
            if (!symId.valid())
                continue;
            const auto sym = graph.symbolText(symId);
            if (sym.empty())
                continue;
            const std::string symStr(sym);
            if (!readStateWeights.contains(symStr))
                continue;
            const auto ord = data.operations.find(data.graph, op);
            if (!ord || ord >= numOps)
                continue;
            ++stateReaderCount[symStr];
            readerOps.emplace_back(ord, symStr);
        }
        for (const auto& [ord, symStr] : readerOps) {
            const double share = readStateWeights[symStr] / static_cast<double>(stateReaderCount[symStr]);
            opTicks[ord] += share;
        }
        stats.readStateMatches = stateReaderCount.size();
    }

    // 2. Match DPI calls and named operations (exact targetImportSymbol, $-suffix, or opSymbol).
    if (!dpiWeights.empty()) {
        std::unordered_map<std::string, std::size_t> dpiOpCount;
        std::vector<std::pair<std::uint32_t, std::string>> dpiOps;
        const auto lookupDpi = [&](std::string_view cand) -> std::string {
            if (cand.empty())
                return {};
            if (dpiWeights.contains(std::string(cand)))
                return std::string(cand);
            const auto dollar = cand.rfind('$');
            if (dollar != std::string_view::npos && dollar + 1 < cand.size()) {
                std::string tail(cand.substr(dollar + 1));
                if (dpiWeights.contains(tail))
                    return tail;
            }
            return {};
        };
        for (const auto op : graph.operations()) {
            const auto kind = graph.opKind(op);
            if (kind == grh::op::dpicImport ||
                (graph.opOperands(op).empty() && graph.opResults(op).empty()))
                continue;
            const auto ord = data.operations.find(data.graph, op);
            if (!ord || ord >= numOps)
                continue;
            std::string matchedKey;
            if (kind == sim::op::dpicCall || kind == grh::op::dpicCall) {
                if (const auto targetName = graph.opAttrRange(op).find("targetImportSymbol")) {
                    const auto s = targetName->value().asString();
                    if (!s.empty()) {
                        matchedKey = lookupDpi(s);
                        if (matchedKey.empty()) {
                            if (const auto imp = graph.findOperation(s)) {
                                if (const auto cName = graph.opAttrRange(imp).find("cName")) {
                                    const auto cs = cName->value().asString();
                                    if (!cs.empty())
                                        matchedKey = lookupDpi(cs);
                                }
                            }
                        }
                    }
                }
            }
            if (matchedKey.empty()) {
                if (const auto opSym = graph.operationSymbol(op); opSym.valid())
                    matchedKey = lookupDpi(graph.symbolText(opSym));
            }
            if (!matchedKey.empty()) {
                ++dpiOpCount[matchedKey];
                dpiOps.emplace_back(ord, std::move(matchedKey));
            }
        }
        for (const auto& [ord, key] : dpiOps) {
            opTicks[ord] += dpiWeights[key] / static_cast<double>(dpiOpCount[key]);
        }
        stats.dpiMatches = dpiOpCount.size();
    }

    // 3. Match value symbols (V) and value indices (I) to their defining operations.
    if (!valSymWeights.empty() || !valIdxWeights.empty()) {
        for (const auto val : graph.values()) {
            double add = 0.0;
            if (!valSymWeights.empty()) {
                if (const auto symId = graph.valueSymbol(val); symId.valid()) {
                    const auto sym = graph.symbolText(symId);
                    if (!sym.empty()) {
                        if (const auto it = valSymWeights.find(std::string(sym)); it != valSymWeights.end())
                            add += it->second;
                    }
                }
            }
            if (!valIdxWeights.empty()) {
                if (const auto it = valIdxWeights.find(val.index); it != valIdxWeights.end())
                    add += it->second;
            }
            if (add <= 0.0)
                continue;
            const auto defOp = graph.valueDef(val);
            if (!defOp)
                continue;
            const auto ord = data.operations.find(data.graph, defOp);
            if (!ord || ord >= numOps)
                continue;
            opTicks[ord] += add;
            ++stats.valueMatches;
        }
    }

    // 4. Pack float array and auto-calibrate unmeasured model-to-tick scale against
    //    the FULL graph expected cost (since sumMeas covers total measured work of all
    //    supernodes anchored onto state/DPI/value ops, NOT just those anchor ops' sizes!).
    data.opRdtscTicks.assign(numOps, 0.0f);
    data.opRdtscRoot.resize(numOps);
    for (std::size_t i = 0; i < numOps; ++i)
        data.opRdtscRoot[i] = static_cast<std::uint32_t>(i);
    data.opRdtscCloneCount.assign(numOps, 1);
    double sumMeas = 0.0;
    double sumAllBase = 0.0;
    for (const auto op : graph.operations()) {
        const auto ord = data.operations.find(data.graph, op);
        if (!ord || ord >= numOps)
            continue;
        sumAllBase += expectedOpCost(op);
        if (opTicks[ord] > 0.0) {
            data.opRdtscTicks[ord] = static_cast<float>(opTicks[ord]);
            sumMeas += opTicks[ord];
            ++stats.opsWeighted;
        }
    }
    stats.totalTicks = sumMeas;
    data.rdtscModelToTickScale =
        (sumMeas > 0.0 && sumAllBase > 0.0) ? std::clamp(sumMeas / sumAllBase, 0.25, 1.0) : 1.0;
    stats.modelToTickScale = data.rdtscModelToTickScale;
    data.rdtscBlend = blend;
    data.hasRdtscWeights = stats.opsWeighted > 0;
    return stats;
}

std::size_t Model::scenarioCount() const noexcept
{
    return data_ ? data_->scenarioCount : 0;
}

std::span<const std::string> Model::scenarioWorkloads() const noexcept
{
    if (!data_)
        return {};
    return data_->scenarioWorkloads;
}

std::span<const double> Model::scenarioWorkloadWeights() const noexcept
{
    if (!data_)
        return {};
    return data_->scenarioWorkloadWeights;
}

bool Model::hasPortableScenarios() const noexcept
{
    return data_ && data_->hasPortableScenarios && data_->scenarioCount > 0;
}

bool Model::portableScenariosStale() const noexcept
{
    if (!data_ || !data_->hasPortableScenarios)
        return false;
    const std::uint64_t curFoldId = eventNeeds_ ? eventNeeds_->foldId : 0;
    return data_->portableDirty || curFoldId != data_->portableBuiltFoldId;
}

const cost::CostEpoch& Model::costEpoch() const noexcept
{
    static const cost::CostEpoch defaultEpoch{};
    return data_ ? data_->costEpoch : defaultEpoch;
}

const TargetTopology& Model::targetTopology() const noexcept
{
    static const TargetTopology defaultTopo{};
    return data_ ? data_->targetTopology : defaultTopo;
}

void Model::setTargetTopology(const TargetTopology& topology)
{
    if (!data_)
        return;
    if (data_.use_count() > 1)
        data_ = std::make_shared<Data>(*data_);
    data_->targetTopology = topology;
    data_->hwPriors = cost::HwCostPriors::forTopology(topology.simThreads, topology.coresPerCcd);
    data_->hwPriors.tscGHz = topology.tscGHz;
    ++data_->costEpoch.placementEpoch;
}

const cost::HwCostPriors& Model::hwPriors() const noexcept
{
    static const cost::HwCostPriors defaultPriors{};
    return data_ ? data_->hwPriors : defaultPriors;
}

void Model::setHwPriors(const cost::HwCostPriors& priors)
{
    if (!data_)
        return;
    if (data_.use_count() > 1)
        data_ = std::make_shared<Data>(*data_);
    data_->hwPriors = priors;
    ++data_->costEpoch.placementEpoch;
}

BitView Model::foldedNeed(core::OperationId operation) const noexcept
{
    if (!data_)
        return {};
    const auto id = data_->operations.find(data_->graph, operation);
    if (!id)
        return {};
    // P0.17 authoritative priority:
    // 1. Final schedule-specific eventNeeds_
    if (eventNeeds_ && id < eventNeeds_->rows.offsets.size() &&
        eventNeeds_->rows.offsets[id] != EventNeeds::unchanged)
        return eventNeeds_->rows.view(id);
    // 2. Validated source-domain boolDiffOpFolded
    if (data_->source == ModelSource::BoolDiff &&
        id < data_->boolDiffOpFolded.offsets.size() &&
        data_->boolDiffOpFolded.offsets[id] != Data::unchanged)
        return data_->boolDiffOpFolded.view(id);
    // 3. Raw semantic demand
    if (id < data_->needed.offsets.size())
        return data_->needed.view(id);
    return {};
}

cost::CostFidelity Model::operationFidelity(core::OperationId operation) const noexcept
{
    if (!data_)
        return cost::CostFidelity::Unknown;
    const auto id = data_->operations.find(data_->graph, operation);
    if (!id)
        return cost::CostFidelity::Unknown;
    if (data_->source == ModelSource::BoolDiff) {
        if (id < data_->opModeled.size() && data_->opModeled[id] == 0)
            return cost::CostFidelity::Unknown;
        return eventNeeds_ ? cost::CostFidelity::ExactSample : cost::CostFidelity::Derived;
    }
    if (data_->source == ModelSource::Profile)
        return cost::CostFidelity::ExactSample;
    if (data_->source == ModelSource::Predefined)
        return cost::CostFidelity::Approximate;
    return cost::CostFidelity::Unknown;
}

double Model::evaluatePhysicalEdgeLatency(cost::DistanceClass dist, std::uint32_t distinctLines,
                                          bool needsSync) const noexcept
{
    return hwPriors().edgeLatencyTicks(dist, distinctLines, needsSync);
}

double Model::evaluateSameLineRemoteNotify(std::uint32_t hitCount) const noexcept
{
    return hwPriors().remoteSameLineNotifyTicks(hitCount);
}

double Model::evaluateCoherenceReacquireProb(double writeRate, double readRate) const noexcept
{
    return cost::HwCostPriors::coherenceReacquireProb(writeRate, readRate);
}

double Model::evaluateWriterBounceDelta(std::uint32_t writersInFromCcd, std::uint32_t writersInToCcd,
                                        std::uint32_t totalWriters) const noexcept
{
    if (totalWriters <= 1)
        return 0.0;
    // Exact O(1) expected concurrent-writer bounce delta from moving 1 writer
    // from CCD a (n_a writers) to CCD b (n_b writers): Delta E[B_C] = 2 * (n_a - n_b - 1) / m.
    const double na = static_cast<double>(writersInFromCcd);
    const double nb = static_cast<double>(writersInToCcd);
    const double m = static_cast<double>(totalWriters);
    return (2.0 * (na - nb - 1.0)) / m;
}

BitView Model::validTransitionMask() const noexcept
{
    if (!data_ || data_->validTransWords.empty())
        return {};
    return {data_->validTransWords, data_->needed.samples};
}

BitView Model::risingPhaseMask() const noexcept
{
    if (!data_ || data_->risingPhaseWords.empty())
        return {};
    return {data_->risingPhaseWords, data_->needed.samples};
}

BitView Model::fallingPhaseMask() const noexcept
{
    if (!data_ || data_->fallingPhaseWords.empty())
        return {};
    return {data_->fallingPhaseWords, data_->needed.samples};
}

BitView Model::exceptionalPhaseMask() const noexcept
{
    if (!data_ || data_->otherPhaseWords.empty())
        return {};
    return {data_->otherPhaseWords, data_->needed.samples};
}

bool Model::isOperationModeled(core::OperationId operation) const noexcept
{
    if (!data_ || data_->opModeled.empty())
        return hasOperationRecord(operation);
    const auto id = data_->operations.find(data_->graph, operation);
    return id != 0 && id < data_->opModeled.size() && data_->opModeled[id] != 0;
}

double Model::zen4OpBodyTicks(core::OperationId operation) const noexcept
{
    if (!data_)
        return 1.0;
    const auto id = data_->operations.find(data_->graph, operation);
    if (id && id < data_->opZen4BodyTicks.size())
        return static_cast<double>(data_->opZen4BodyTicks[id]);
    return static_cast<double>(size(operation));
}

double Model::conditionalWakeProb(std::span<const core::OperationId> members,
                                  BitView eligibleMask) const noexcept
{
    if (!data_ || members.empty())
        return 1.0;
    const auto words = data_->needed.wordsPerRow;
    if (words == 0 || eligibleMask.words.size() < words)
        return supernodeWakeProb(members);
    const auto viewOp = [&](std::uint32_t id) noexcept -> BitView {
        if (eventNeeds_ && id < eventNeeds_->rows.offsets.size() &&
            eventNeeds_->rows.offsets[id] != EventNeeds::unchanged)
            return eventNeeds_->rows.view(id);
        if (data_->source == ModelSource::BoolDiff &&
            id < data_->boolDiffOpFolded.offsets.size() &&
            data_->boolDiffOpFolded.offsets[id] != Data::unchanged)
            return data_->boolDiffOpFolded.view(id);
        return data_->needed.view(id);
    };

    std::array<Word, 64> stackUnion{};
    std::vector<Word> heapUnion;
    Word* acc = stackUnion.data();
    if (words > stackUnion.size()) {
        heapUnion.assign(words, 0);
        acc = heapUnion.data();
    } else {
        std::fill_n(acc, words, Word{0});
    }
    bool anyKnown = false;
    for (const auto op : members) {
        const auto id = data_->operations.find(data_->graph, op);
        if (!id)
            continue;
        anyKnown = true;
        const auto bv = viewOp(id);
        for (std::size_t w = 0; w < words; ++w)
            acc[w] |= bv.words[w];
    }
    if (!anyKnown)
        return 1.0;

    if (data_->source == ModelSource::BoolDiff && !data_->workloads.empty()) {
        double wSum = 0.0;
        double pSum = 0.0;
        for (const auto& wl : data_->workloads) {
            std::size_t hits = 0;
            std::size_t denom = 0;
            for (std::size_t i = 0; i < wl.wordCount; ++i) {
                const std::size_t wi = wl.wordBegin + i;
                const Word m = eligibleMask.words[wi];
                denom += static_cast<std::size_t>(std::popcount(m));
                hits += static_cast<std::size_t>(std::popcount(acc[wi] & m));
            }
            if (denom > 0) {
                pSum += wl.weight * (static_cast<double>(hits) / static_cast<double>(denom));
                wSum += wl.weight;
            }
        }
        return wSum > 0.0 ? (pSum / wSum) : 0.0;
    }

    std::size_t hits = 0;
    std::size_t denom = 0;
    for (std::size_t w = 0; w < words; ++w) {
        const Word m = eligibleMask.words[w];
        denom += static_cast<std::size_t>(std::popcount(m));
        hits += static_cast<std::size_t>(std::popcount(acc[w] & m));
    }
    return denom > 0 ? (static_cast<double>(hits) / static_cast<double>(denom)) : 0.0;
}

PhaseActivitySummary Model::phaseConditionalSummary(std::span<const core::OperationId> members) const noexcept
{
    PhaseActivitySummary out;
    if (!data_ || members.empty())
        return out;
    out.wakeAll = supernodeWakeProb(members);
    const auto words = data_->needed.wordsPerRow;
    if (words == 0 || data_->risingPhaseWords.size() < words || data_->fallingPhaseWords.size() < words) {
        out.wakeRising = out.wakeAll;
        out.wakeMaxRising = supernodeMaxWakeProb(members);
        out.wakeFalling = 0.0;
        return out;
    }

    const auto viewOp = [&](std::uint32_t id) noexcept -> BitView {
        if (eventNeeds_ && id < eventNeeds_->rows.offsets.size() &&
            eventNeeds_->rows.offsets[id] != EventNeeds::unchanged)
            return eventNeeds_->rows.view(id);
        if (data_->source == ModelSource::BoolDiff &&
            id < data_->boolDiffOpFolded.offsets.size() &&
            data_->boolDiffOpFolded.offsets[id] != Data::unchanged)
            return data_->boolDiffOpFolded.view(id);
        return data_->needed.view(id);
    };

    std::array<Word, 64> stackUnion{};
    std::vector<Word> heapUnion;
    Word* acc = stackUnion.data();
    if (words > stackUnion.size()) {
        heapUnion.assign(words, 0);
        acc = heapUnion.data();
    } else {
        std::fill_n(acc, words, Word{0});
    }
    bool anyKnown = false;
    for (const auto op : members) {
        const auto id = data_->operations.find(data_->graph, op);
        if (!id)
            continue;
        anyKnown = true;
        const auto bv = viewOp(id);
        for (std::size_t w = 0; w < words; ++w)
            acc[w] |= bv.words[w];
    }
    if (!anyKnown)
        return out;

    double rWSum = 0.0, rPSum = 0.0, rMax = 0.0;
    double fWSum = 0.0, fPSum = 0.0;
    std::uint32_t totRHits = 0, totRDenom = 0, totFHits = 0, totFDenom = 0;
    for (const auto& wl : data_->workloads) {
        std::size_t rHits = 0, rDen = 0, fHits = 0, fDen = 0;
        for (std::size_t i = 0; i < wl.wordCount; ++i) {
            const std::size_t wi = wl.wordBegin + i;
            const Word rm = data_->risingPhaseWords[wi];
            const Word fm = data_->fallingPhaseWords[wi];
            rDen += static_cast<std::size_t>(std::popcount(rm));
            rHits += static_cast<std::size_t>(std::popcount(acc[wi] & rm));
            fDen += static_cast<std::size_t>(std::popcount(fm));
            fHits += static_cast<std::size_t>(std::popcount(acc[wi] & fm));
        }
        totRHits += static_cast<std::uint32_t>(rHits);
        totRDenom += static_cast<std::uint32_t>(rDen);
        totFHits += static_cast<std::uint32_t>(fHits);
        totFDenom += static_cast<std::uint32_t>(fDen);
        if (rDen > 0) {
            const double pr = static_cast<double>(rHits) / static_cast<double>(rDen);
            rPSum += wl.weight * pr;
            rWSum += wl.weight;
            rMax = std::max(rMax, pr);
        }
        if (fDen > 0) {
            const double pf = static_cast<double>(fHits) / static_cast<double>(fDen);
            fPSum += wl.weight * pf;
            fWSum += wl.weight;
        }
    }
    out.risingHits = totRHits;
    out.risingDenom = totRDenom;
    out.fallingHits = totFHits;
    out.fallingDenom = totFDenom;
    out.wakeRising = rWSum > 0.0 ? (rPSum / rWSum) : out.wakeAll;
    out.wakeMaxRising = rWSum > 0.0 ? rMax : supernodeMaxWakeProb(members);
    out.wakeFalling = fWSum > 0.0 ? (fPSum / fWSum) : 0.0;
    return out;
}

double Model::valueToggleProbOnMask(core::ValueId value, BitView eligibleMask) const noexcept
{
    if (!data_ || !value)
        return 1.0;
    if (isConstantValue(value))
        return 0.0;
    const auto id = data_->values.find(data_->graph, value);
    if (!id)
        return 1.0;
    const auto words = data_->changed.wordsPerRow;
    if (words == 0 || eligibleMask.words.size() < words)
        return toggleProb(value);
    const auto bv = data_->changed.view(id);
    if (data_->source == ModelSource::BoolDiff && !data_->workloads.empty()) {
        double wSum = 0.0, pSum = 0.0;
        for (const auto& wl : data_->workloads) {
            std::size_t hits = 0, denom = 0;
            for (std::size_t i = 0; i < wl.wordCount; ++i) {
                const std::size_t wi = wl.wordBegin + i;
                const Word m = eligibleMask.words[wi];
                denom += static_cast<std::size_t>(std::popcount(m));
                hits += static_cast<std::size_t>(std::popcount(bv.words[wi] & m));
            }
            if (denom > 0) {
                pSum += wl.weight * (static_cast<double>(hits) / static_cast<double>(denom));
                wSum += wl.weight;
            }
        }
        return wSum > 0.0 ? (pSum / wSum) : 0.0;
    }
    std::size_t hits = 0, denom = 0;
    for (std::size_t w = 0; w < words; ++w) {
        const Word m = eligibleMask.words[w];
        denom += static_cast<std::size_t>(std::popcount(m));
        hits += static_cast<std::size_t>(std::popcount(bv.words[w] & m));
    }
    return denom > 0 ? (static_cast<double>(hits) / static_cast<double>(denom)) : 0.0;
}

double Model::stateChangeProbOnMask(core::OperationId stateDecl, BitView eligibleMask) const noexcept
{
    if (!data_ || !stateDecl)
        return 1.0;
    const auto id = data_->operations.find(data_->graph, stateDecl);
    if (!id || id >= data_->boolDiffStateChanges.offsets.size())
        return stateChangeProb(stateDecl);
    const auto words = data_->boolDiffStateChanges.wordsPerRow;
    if (words == 0 || eligibleMask.words.size() < words)
        return stateChangeProb(stateDecl);
    const auto bv = data_->boolDiffStateChanges.view(id);
    if (data_->source == ModelSource::BoolDiff && !data_->workloads.empty()) {
        double wSum = 0.0, pSum = 0.0;
        for (const auto& wl : data_->workloads) {
            std::size_t hits = 0, denom = 0;
            for (std::size_t i = 0; i < wl.wordCount; ++i) {
                const std::size_t wi = wl.wordBegin + i;
                const Word m = eligibleMask.words[wi];
                denom += static_cast<std::size_t>(std::popcount(m));
                hits += static_cast<std::size_t>(std::popcount(bv.words[wi] & m));
            }
            if (denom > 0) {
                pSum += wl.weight * (static_cast<double>(hits) / static_cast<double>(denom));
                wSum += wl.weight;
            }
        }
        return wSum > 0.0 ? (pSum / wSum) : 0.0;
    }
    std::size_t hits = 0, denom = 0;
    for (std::size_t w = 0; w < words; ++w) {
        const Word m = eligibleMask.words[w];
        denom += static_cast<std::size_t>(std::popcount(m));
        hits += static_cast<std::size_t>(std::popcount(bv.words[w] & m));
    }
    return denom > 0 ? (static_cast<double>(hits) / static_cast<double>(denom)) : 0.0;
}

ActivationCostEstimate Model::estimatePhysicalActivationCost(double changeProb,
                                                               const PhysicalActivationSite& site) const noexcept
{
    ActivationCostEstimate est;
    const std::uint32_t totalWords = site.localWords + site.intraCcdWords + site.crossCcdWords;
    if (totalWords == 0 || changeProb <= 0.0)
        return est;

    const auto& topo = targetTopology();
    const auto& priors = hwPriors();
    const double p = std::clamp(changeProb, 0.0, 1.0);
    // P1.04: scenario-conditioned novelty probability (1 - P(bit already set)).
    // Negative existingBitProb falls back to conservative derived novelty (0.65).
    const double pAlreadySet = (site.existingBitProb >= 0.0) ? std::clamp(site.existingBitProb, 0.0, 1.0) : 0.35;
    const double pNovel = 1.0 - pAlreadySet;

    const std::uint32_t effRemoteCcds = (topo.ccdCount <= 1u)
        ? 0u
        : std::min(site.remoteCcdCount, topo.ccdCount - 1u);
    const std::uint32_t effCrossWords = (topo.ccdCount <= 1u) ? 0u : site.crossCcdWords;
    const std::uint32_t effIntraWords = (topo.ccdCount <= 1u)
        ? (site.intraCcdWords + site.crossCcdWords)
        : site.intraCcdWords;

    est.physicalWords = totalWords;
    est.physicalLines = site.distinctLines > 0 ? site.distinctLines : std::max<std::uint32_t>(1u, totalWords);
    est.remoteCcdCount = effRemoteCcds;
    est.expectedWordMerges = p * static_cast<double>(totalWords);
    est.expectedAtomicRmw = p * pNovel * static_cast<double>(effIntraWords + effCrossWords);

    // Local non-atomic byte updates (ordered / single-writer W5.0.3 ActivityBytes).
    const double localCost = static_cast<double>(site.localWords) * priors.localNonAtomicByteTicks;

    // Intra-CCD concurrent atomic updates with read-before-RMW.
    const double intraPerWord = pAlreadySet * priors.alreadySetHitTicks +
                                pNovel * (priors.uncontendedAtomicTicks +
                                          0.15 * priors.firstLineJumpIntraCcdTicks);
    const double intraCost = static_cast<double>(effIntraWords) * intraPerWord;

    // Cross-CCD concurrent atomic updates: include writer contention slope & same-line ownership episodes.
    const std::uint32_t extraWriters = site.concurrentWritersOnLine > 1 ? (site.concurrentWritersOnLine - 1u) : 0u;
    const double contendedAtomic = priors.uncontendedAtomicTicks +
                                   static_cast<double>(std::min<std::uint32_t>(extraWriters, 7u)) *
                                       priors.contendedAtomicSlopeCrossCcd;
    const double crossPerWord = pAlreadySet * priors.alreadySetHitTicks + pNovel * contendedAtomic;
    const std::uint32_t remoteLines = (effCrossWords > 0 && effRemoteCcds > 0)
        ? std::min(est.physicalLines, std::max<std::uint32_t>(1u, effCrossWords))
        : 0u;
    const double crossLineOwner = (remoteLines > 0)
        ? (pNovel * static_cast<double>(remoteLines) *
           (0.20 * priors.remoteSameLineNotifyTicks(std::max<std::uint32_t>(1u, effCrossWords / remoteLines))))
        : 0.0;
    const double crossCost = static_cast<double>(effCrossWords) * crossPerWord + crossLineOwner;

    est.expectedTicks = p * (localCost + intraCost + crossCost);
    return est;
}

ActivationCostEstimate Model::estimateActivationCost(double changeProb, std::uint32_t fanoutReaders,
                                                     std::uint32_t remoteCcds) const noexcept
{
    if (fanoutReaders == 0 || changeProb <= 0.0)
        return {};
    const auto& topo = targetTopology();
    const std::uint32_t physWords = std::max<std::uint32_t>(1u, (fanoutReaders + 7u) / 8u);
    const std::uint32_t physLines = std::min(physWords, std::max<std::uint32_t>(1u, (fanoutReaders + 23u) / 24u));

    PhysicalActivationSite site;
    site.distinctLines = physLines;
    site.remoteCcdCount = (topo.ccdCount <= 1u) ? 0u : std::min(remoteCcds, topo.ccdCount - 1u);
    if (topo.simThreads <= 1u) {
        site.localWords = physWords;
    } else if (topo.ccdCount <= 1u || site.remoteCcdCount == 0) {
        site.intraCcdWords = physWords;
    } else {
        const double remoteFrac = static_cast<double>(site.remoteCcdCount) / static_cast<double>(topo.ccdCount);
        site.crossCcdWords = std::max<std::uint32_t>(
            1u, static_cast<std::uint32_t>(std::llround(static_cast<double>(physWords) * remoteFrac)));
        site.crossCcdWords = std::min(site.crossCcdWords, physWords);
        site.intraCcdWords = physWords - site.crossCcdWords;
        site.concurrentWritersOnLine = std::min<std::uint32_t>(8u, 1u + site.remoteCcdCount);
    }
    return estimatePhysicalActivationCost(changeProb, site);
}

ConditionalProbResult Model::trueProbGiven(core::ValueId condition, BitView executedMask) const noexcept
{
    ConditionalProbResult out;
    if (!data_ || !condition)
        return out;
    const auto words = data_->conditions.wordsPerRow;
    if (words == 0 || executedMask.words.size() < words)
        return out;
    const auto id = data_->values.find(data_->graph, condition);
    if (!id)
        return out;
    const auto condBv = data_->conditions.view(id);
    if (condBv.words.size() < words)
        return out;

    const bool hasWl = (data_->source == ModelSource::BoolDiff && !data_->workloads.empty());
    if (hasWl) {
        double wNum = 0.0;
        double wDen = 0.0;
        std::uint32_t totHits = 0;
        std::uint32_t totElig = 0;
        for (const auto& wl : data_->workloads) {
            std::size_t hits = 0;
            std::size_t elig = 0;
            for (std::size_t i = 0; i < wl.wordCount; ++i) {
                const std::size_t wi = wl.wordBegin + i;
                const Word ex = executedMask.words[wi];
                elig += static_cast<std::size_t>(std::popcount(ex));
                hits += static_cast<std::size_t>(std::popcount(condBv.words[wi] & ex));
            }
            totHits += static_cast<std::uint32_t>(hits);
            totElig += static_cast<std::uint32_t>(elig);
            if (elig > 0) {
                wNum += wl.weight * (static_cast<double>(hits) / static_cast<double>(elig));
                wDen += wl.weight;
            }
        }
        out.hits = totHits;
        out.eligible = totElig;
        out.weightedNumerator = wNum;
        out.weightedDenominator = wDen;
        out.valid = (totElig > 0 && wDen > 0.0);
        out.probability = out.valid ? (wNum / wDen) : 0.0;
        out.fidelity = out.valid ? cost::CostFidelity::ExactSample : cost::CostFidelity::Unknown;
        return out;
    }

    std::size_t hits = 0;
    std::size_t elig = 0;
    for (std::size_t w = 0; w < words; ++w) {
        const Word ex = executedMask.words[w];
        elig += static_cast<std::size_t>(std::popcount(ex));
        hits += static_cast<std::size_t>(std::popcount(condBv.words[w] & ex));
    }
    out.hits = static_cast<std::uint32_t>(hits);
    out.eligible = static_cast<std::uint32_t>(elig);
    out.weightedNumerator = static_cast<double>(hits);
    out.weightedDenominator = static_cast<double>(elig);
    out.valid = (elig > 0);
    out.probability = out.valid ? (static_cast<double>(hits) / static_cast<double>(elig)) : 0.0;
    out.fidelity = out.valid
        ? (data_->source == ModelSource::Predefined ? cost::CostFidelity::Approximate : cost::CostFidelity::ExactSample)
        : cost::CostFidelity::Unknown;
    return out;
}

ConditionalProbResult Model::trueProbGiven(core::ValueId condition,
                                           std::span<const core::OperationId> regionMembers) const noexcept
{
    if (!data_ || regionMembers.empty())
        return {};
    const auto words = data_->needed.wordsPerRow;
    if (words == 0)
        return {};
    std::array<Word, 64> stackUnion{};
    std::vector<Word> heapUnion;
    Word* acc = stackUnion.data();
    if (words > stackUnion.size()) {
        heapUnion.assign(words, 0);
        acc = heapUnion.data();
    } else {
        std::fill_n(acc, words, Word{0});
    }
    bool anyKnown = false;
    for (const auto op : regionMembers) {
        const auto bv = foldedNeed(op);
        if (bv.words.size() < words)
            continue;
        anyKnown = true;
        for (std::size_t w = 0; w < words; ++w)
            acc[w] |= bv.words[w];
    }
    if (!anyKnown)
        return {};
    return trueProbGiven(condition, {std::span<const Word>(acc, words), data_->needed.samples});
}

BranchPredictStats Model::evaluateBranch(core::ValueId condition, BitView executedMask) const noexcept
{
    BranchPredictStats out;
    const auto& priors = hwPriors();
    if (!data_ || !condition)
        return out;
    const auto words = data_->conditions.wordsPerRow;
    const auto id = data_->values.find(data_->graph, condition);
    if (!id || words == 0 || executedMask.words.size() < words) {
        // IID fallback (§5.8): m_2(p) = p*(1-p) / (p^2 + (1-p)^2).
        const double p = std::clamp(trueProb(condition), 0.0, 1.0);
        const double denom = p * p + (1.0 - p) * (1.0 - p);
        out.trueProb = p;
        out.transitionProb = 2.0 * p * (1.0 - p);
        out.mispredictRate2Bit = denom > 1e-12 ? ((p * (1.0 - p)) / denom) : 0.0;
        out.expectedMispredictTicks = out.mispredictRate2Bit * priors.branchMispredictTicks;
        out.fidelity = cost::CostFidelity::Approximate;
        out.valid = false;
        return out;
    }

    const auto condBv = data_->conditions.view(id);
    if (condBv.words.size() < words)
        return out;
    const bool isConst = isConstantValue(condition);

    const auto evalSpan = [&](std::size_t wBeg, std::size_t wCnt,
                              std::size_t& execCnt, std::size_t& trueCnt,
                              std::size_t& transHits, std::size_t& transDen,
                              std::size_t& missCnt) noexcept {
        std::uint8_t state = 1; // Canonical weakly not-taken reset.
        bool hasPrev = false;
        std::uint8_t prevBit = 0;
        for (std::size_t i = 0; i < wCnt; ++i) {
            const std::size_t wi = wBeg + i;
            const Word ex = executedMask.words[wi];
            if (ex == 0)
                continue;
            const unsigned cnt = static_cast<unsigned>(std::popcount(ex));
            const std::uint64_t packed = packMaskedBits(condBv.words[wi], ex);
            execCnt += cnt;
            trueCnt += static_cast<std::size_t>(std::popcount(packed));

            if (!isConst) {
                const std::uint64_t validMask = (cnt == 64u) ? ~std::uint64_t{0} : ((std::uint64_t{1} << cnt) - 1u);
                const std::uint64_t shifted = (packed << 1) |
                                              (hasPrev ? static_cast<std::uint64_t>(prevBit) : (packed & 1u));
                const std::uint64_t diffMask = (packed ^ shifted) & validMask;
                transHits += static_cast<std::size_t>(std::popcount(diffMask));
                transDen += hasPrev ? cnt : (cnt > 0 ? cnt - 1u : 0u);
                prevBit = static_cast<std::uint8_t>((packed >> (cnt - 1u)) & 1u);
                hasPrev = true;

                // Bit-parallel chronological 2-bit saturating counter replay (8 bits per LUT step).
                std::uint64_t remBits = packed;
                unsigned rem = cnt;
                while (rem >= 8u) {
                    const auto e = kSat2Lut[state][remBits & 0xFFu];
                    state = e.nextState;
                    missCnt += e.mispredicts;
                    remBits >>= 8;
                    rem -= 8u;
                }
                for (unsigned b = 0; b < rem; ++b) {
                    const bool y = ((remBits >> b) & 1u) != 0;
                    const bool pred = (state >= 2u);
                    missCnt += static_cast<std::size_t>(pred != y);
                    if (y) {
                        if (state < 3u)
                            ++state;
                    } else {
                        if (state > 0u)
                            --state;
                    }
                }
            }
        }
    };

    const bool hasWl = (data_->source == ModelSource::BoolDiff && !data_->workloads.empty());
    if (hasWl) {
        double wSum = 0.0;
        double pSum = 0.0;
        double trWSum = 0.0;
        double trSum = 0.0;
        double missSum = 0.0;
        double execRateSum = 0.0;
        double execRateWSum = 0.0;
        std::size_t totExec = 0;
        std::size_t totMiss = 0;

        for (const auto& wl : data_->workloads) {
            std::size_t execCnt = 0, trueCnt = 0, transHits = 0, transDen = 0, missCnt = 0;
            evalSpan(wl.wordBegin, wl.wordCount, execCnt, trueCnt, transHits, transDen, missCnt);
            totExec += execCnt;
            totMiss += missCnt;
            if (wl.validTransitions > 0) {
                execRateSum += wl.weight * (static_cast<double>(execCnt) / static_cast<double>(wl.validTransitions));
                execRateWSum += wl.weight;
            }
            if (execCnt > 0) {
                pSum += wl.weight * (static_cast<double>(trueCnt) / static_cast<double>(execCnt));
                missSum += wl.weight * (static_cast<double>(missCnt) / static_cast<double>(execCnt));
                wSum += wl.weight;
            }
            if (transDen > 0) {
                trSum += wl.weight * (static_cast<double>(transHits) / static_cast<double>(transDen));
                trWSum += wl.weight;
            }
        }
        out.executedSamples = static_cast<std::uint32_t>(totExec);
        out.mispredicts = static_cast<std::uint32_t>(totMiss);
        out.valid = (totExec > 0 && wSum > 0.0);
        if (out.valid) {
            out.trueProb = pSum / wSum;
            out.transitionProb = (!isConst && trWSum > 0.0) ? (trSum / trWSum) : 0.0;
            out.mispredictRate2Bit = isConst ? 0.0 : (missSum / wSum);
            const double execProb = execRateWSum > 0.0 ? std::clamp(execRateSum / execRateWSum, 0.0, 1.0) : 1.0;
            out.expectedMispredictTicks = execProb * out.mispredictRate2Bit * priors.branchMispredictTicks;
            out.fidelity = cost::CostFidelity::ExactSample;
        }
        return out;
    }

    std::size_t execCnt = 0, trueCnt = 0, transHits = 0, transDen = 0, missCnt = 0;
    evalSpan(0, words, execCnt, trueCnt, transHits, transDen, missCnt);
    out.executedSamples = static_cast<std::uint32_t>(execCnt);
    out.mispredicts = static_cast<std::uint32_t>(missCnt);
    out.valid = (execCnt > 0);
    if (out.valid) {
        out.trueProb = static_cast<double>(trueCnt) / static_cast<double>(execCnt);
        out.transitionProb = (!isConst && transDen > 0)
            ? (static_cast<double>(transHits) / static_cast<double>(transDen))
            : 0.0;
        out.mispredictRate2Bit = isConst ? 0.0 : (static_cast<double>(missCnt) / static_cast<double>(execCnt));
        const double execProb = data_->needed.samples > 0
            ? std::clamp(static_cast<double>(execCnt) / static_cast<double>(data_->needed.samples), 0.0, 1.0)
            : 1.0;
        out.expectedMispredictTicks = execProb * out.mispredictRate2Bit * priors.branchMispredictTicks;
        out.fidelity = (data_->source == ModelSource::Predefined)
            ? cost::CostFidelity::Approximate
            : cost::CostFidelity::ExactSample;
    }
    return out;
}

BranchPredictStats Model::evaluateBranch(core::ValueId condition,
                                         std::span<const core::OperationId> regionMembers) const noexcept
{
    if (!data_ || regionMembers.empty())
        return {};
    const auto words = data_->needed.wordsPerRow;
    if (words == 0)
        return {};
    std::array<Word, 64> stackUnion{};
    std::vector<Word> heapUnion;
    Word* acc = stackUnion.data();
    if (words > stackUnion.size()) {
        heapUnion.assign(words, 0);
        acc = heapUnion.data();
    } else {
        std::fill_n(acc, words, Word{0});
    }
    bool anyKnown = false;
    for (const auto op : regionMembers) {
        const auto bv = foldedNeed(op);
        if (bv.words.size() < words)
            continue;
        anyKnown = true;
        for (std::size_t w = 0; w < words; ++w)
            acc[w] |= bv.words[w];
    }
    if (!anyKnown)
        return {};
    return evaluateBranch(condition, {std::span<const Word>(acc, words), data_->needed.samples});
}

double Model::transitionProbGiven(core::ValueId condition, BitView executedMask) const noexcept
{
    return evaluateBranch(condition, executedMask).transitionProb;
}

double Model::mispredictRate2Bit(core::ValueId condition, BitView executedMask) const noexcept
{
    return evaluateBranch(condition, executedMask).mispredictRate2Bit;
}

PortableScenarioStats Model::buildPortableScenarios(std::size_t count, const TargetTopology* topology)
{
    PortableScenarioStats stats;
    if (!data_ || data_->source != ModelSource::BoolDiff || data_->workloads.empty() || count == 0)
        return stats;

    if (data_.use_count() > 1)
        data_ = std::make_shared<Data>(*data_);
    auto& data = *data_;
    if (topology) {
        data.targetTopology = *topology;
        data.hwPriors = cost::HwCostPriors::forTopology(topology->simThreads, topology->coresPerCcd);
        data.hwPriors.tscGHz = topology->tscGHz;
    }

    const std::size_t numWl = data.workloads.size();
    double totalWeight = 0.0;
    for (const auto& wl : data.workloads)
        totalWeight += wl.weight;
    if (totalWeight <= 0.0)
        totalWeight = static_cast<double>(numWl);

    // 1. Collect per-workload rising-edge transition candidates (falling back to validTrans if clockless).
    std::vector<std::vector<PortableScenarioSlot>> wlCandidates(numWl);
    std::size_t totalRising = 0;
    for (std::uint16_t wi = 0; wi < static_cast<std::uint16_t>(numWl); ++wi) {
        const auto& wl = data.workloads[wi];
        const bool hasRising = wl.validRising > 0;
        const auto& maskVec = hasRising ? data.risingPhaseWords : data.validTransWords;
        for (std::size_t i = 0; i < wl.wordCount; ++i) {
            const std::uint32_t wIdx = static_cast<std::uint32_t>(wl.wordBegin + i);
            Word m = (wIdx < maskVec.size()) ? maskVec[wIdx] : Word{0};
            while (m) {
                const auto bit = static_cast<std::uint8_t>(std::countr_zero(m));
                wlCandidates[wi].push_back({wIdx, bit, wi});
                m &= m - 1;
            }
        }
        totalRising += wlCandidates[wi].size();
    }
    stats.risingCandidates = totalRising;
    if (totalRising == 0)
        return stats;

    // 2. Deterministically stratify K scenarios across workloads (e.g. 32/32/32 for K=96, 3 workloads)
    //    with explicit scenarioWorkloadWeights preserving the exact trace blend (e.g. 0.45/0.35/0.20)!
    std::vector<PortableScenarioSlot> chosen;
    std::vector<std::string> workloads;
    std::vector<double> scenWeights;
    chosen.reserve(count);
    workloads.reserve(count);
    scenWeights.reserve(count);

    std::size_t activeWls = 0;
    for (const auto& c : wlCandidates)
        if (!c.empty())
            ++activeWls;
    const std::size_t basePerWl = std::max<std::size_t>(1, count / activeWls);
    std::size_t rem = count > basePerWl * activeWls ? (count - basePerWl * activeWls) : 0;

    for (std::uint16_t wi = 0; wi < static_cast<std::uint16_t>(numWl); ++wi) {
        const auto& cands = wlCandidates[wi];
        if (cands.empty())
            continue;
        std::size_t want = basePerWl + (rem > 0 ? 1 : 0);
        if (rem > 0)
            --rem;
        const std::size_t take = std::min(want, cands.size());
        if (take == 0)
            continue;
        ++stats.workloadsCovered;
        const double wlShare = (data.workloads[wi].weight / totalWeight) / static_cast<double>(take);
        const std::string& lbl = data.workloads[wi].label.empty()
            ? ("wl" + std::to_string(wi))
            : data.workloads[wi].label;
        for (std::size_t j = 0; j < take; ++j) {
            const std::size_t idx = (take == 1) ? 0 : ((j * (cands.size() - 1)) / (take - 1));
            chosen.push_back(cands[idx]);
            workloads.push_back(lbl);
            scenWeights.push_back(wlShare);
        }
    }

    const std::size_t K = chosen.size();
    if (K == 0)
        return stats;

    // Normalize weights to sum to exactly 1.0.
    double wNorm = 0.0;
    for (const double w : scenWeights)
        wNorm += w;
    if (wNorm > 0.0) {
        for (double& w : scenWeights)
            w /= wNorm;
    }

    // 3. Compact every operation's canonical foldedNeed() row into K-bit masks (P0.17, P0.19).
    const std::size_t wordsPerOp = (K + 63) / 64;
    const std::size_t numOps = data.needed.offsets.size();
    std::vector<std::uint32_t> opRow(numOps, Data::noScenarioRow);
    std::vector<Word> opBits;
    opBits.reserve(std::min<std::size_t>(numOps, 250000) * wordsPerOp);

    std::vector<Word> tmpMask(wordsPerOp, 0);
    double meanTicksSum = 0.0;
    const EventNeeds* curEventNeeds = eventNeeds_.get();
    for (std::uint32_t o = 1; o < static_cast<std::uint32_t>(numOps); ++o) {
        if (o < data.opModeled.size() && data.opModeled[o])
            ++stats.opsModeled;
        else
            ++stats.opsUnmodeled;

        // P0.17: consume canonical eventNeeds_ -> boolDiffOpFolded -> needed.
        BitView bv;
        bool fromEventNeeds = false;
        if (curEventNeeds && o < curEventNeeds->rows.offsets.size() &&
            curEventNeeds->rows.offsets[o] != EventNeeds::unchanged) {
            bv = curEventNeeds->rows.view(o);
            fromEventNeeds = true;
        } else if (o < data.boolDiffOpFolded.offsets.size() &&
                   data.boolDiffOpFolded.offsets[o] != Data::unchanged) {
            bv = data.boolDiffOpFolded.view(o);
        } else {
            bv = data.needed.view(o);
        }
        if (bv.words.empty())
            continue;
        const bool isEvOp = fromEventNeeds || (o < data.opIsEventOp.size() && data.opIsEventOp[o] != 0);
        std::fill(tmpMask.begin(), tmpMask.end(), Word{0});
        Word any = 0;
        for (std::size_t s = 0; s < K; ++s) {
            const auto& sl = chosen[s];
            if (sl.wordIdx >= bv.words.size())
                continue;
            Word w = bv.words[sl.wordIdx];
            // Phase-6 P6A: carry falling-edge post-NBA transitions of pre-fold non-event ops
            // (registerReadPort + register-driven comb cones) forward onto risingPhaseWords!
            if (!isEvOp && w != 0 && sl.workloadIdx < data.workloads.size() &&
                data.workloads[sl.workloadIdx].validRising > 0 &&
                sl.wordIdx < data.risingPhaseWords.size()) {
                const Word hit = data.risingPhaseWords[sl.wordIdx];
                if (hit != 0) {
                    if (sl.wordIdx < data.validTransWords.size())
                        w &= data.validTransWords[sl.wordIdx];
                    const Word missed = ~hit;
                    w = hit & (w | (missed + (w & missed)));
                }
            }
            if (((w >> sl.bitPos) & Word{1}) != 0) {
                tmpMask[s / 64] |= (Word{1} << (s % 64));
                any |= Word{1};
            }
        }
        if (any) {
            opRow[o] = static_cast<std::uint32_t>(opBits.size() / wordsPerOp);
            opBits.insert(opBits.end(), tmpMask.begin(), tmpMask.end());
            const double bodyT = (o < data.opZen4BodyTicks.size())
                ? static_cast<double>(data.opZen4BodyTicks[o])
                : static_cast<double>(data.operationSizes[o]);
            double activeWeight = 0.0;
            for (std::size_t s = 0; s < K; ++s) {
                if ((tmpMask[s / 64] >> (s % 64)) & Word{1})
                    activeWeight += scenWeights[s];
            }
            meanTicksSum += bodyT * activeWeight;
        }
    }

    data.scenarioCount = K;
    data.scenarioWorkloads = std::move(workloads);
    data.scenarioWorkloadWeights = std::move(scenWeights);
    data.hasPortableScenarios = true;
    data.portableDirty = false;
    data.portableBuiltFoldId = curEventNeeds ? curEventNeeds->foldId : 0;
    data.portableWordsPerOp = wordsPerOp;
    data.portableSlots = std::move(chosen);
    data.portableOpRow = std::move(opRow);
    data.portableOpBits = std::move(opBits);
    ++data.costEpoch.semanticEpoch;
    // Clear external TSV arrays so nodeScenarioWeights() uses the portable model cleanly.
    data.opScenarioRow.clear();
    data.scenarioTicks.clear();

    stats.scenarioCount = K;
    stats.meanTotalTicks = meanTicksSum;
    return stats;
}

PortableScenarioStats Model::refreshPortableScenarios()
{
    if (!data_ || !data_->hasPortableScenarios || data_->scenarioCount == 0)
        return {};
    return buildPortableScenarios(data_->scenarioCount, nullptr);
}

NodeDurationStats Model::predictedNodeDurationStats(std::uint64_t staticCost,
                                                    std::span<const core::OperationId> members,
                                                    cost::ExecutionMode mode) const noexcept
{
    NodeDurationStats st;
    if (!data_) {
        st.meanTicks = static_cast<double>(staticCost);
        st.bodyTicks = st.meanTicks;
        st.fidelity = cost::CostFidelity::Unknown;
        return st;
    }
    st.fidelity = cost::CostFidelity::Derived;
    for (const auto op : members) {
        if (operationFidelity(op) == cost::CostFidelity::Unknown) {
            st.fidelity = cost::CostFidelity::Unknown;
            break;
        }
    }
    const std::size_t K = scenarioCount();
    if (K > 0) {
        std::array<std::uint64_t, 128> stackOut{};
        std::vector<std::uint64_t> heapOut;
        std::span<std::uint64_t> outSpan;
        if (K <= stackOut.size()) {
            outSpan = std::span<std::uint64_t>(stackOut.data(), K);
        } else {
            heapOut.resize(K);
            outSpan = heapOut;
        }
        const std::size_t n = nodeScenarioWeights(staticCost, members, outSpan, mode);
        if (n > 0) {
            const bool hasW = data_->scenarioWorkloadWeights.size() >= n;
            double mean = 0.0;
            for (std::size_t s = 0; s < n; ++s) {
                const double w = hasW ? data_->scenarioWorkloadWeights[s] : (1.0 / static_cast<double>(n));
                mean += w * static_cast<double>(outSpan[s]);
            }
            double var = 0.0;
            for (std::size_t s = 0; s < n; ++s) {
                const double w = hasW ? data_->scenarioWorkloadWeights[s] : (1.0 / static_cast<double>(n));
                const double d = static_cast<double>(outSpan[s]) - mean;
                var += w * d * d;
            }
            st.meanTicks = mean;
            st.varianceTicks = var;
            st.bodyTicks = mean;
            st.dispatchTicks = (mode == cost::ExecutionMode::DirectFastPure) ? 0.0 : data_->hwPriors.dispatchStepTicks;
            return st;
        }
    }
    // Analytic Bernoulli fallback: pure local body invariant across 8T/64T.
    const auto sum = summarizeNode(staticCost, members);
    double bodySum = 0.0;
    for (const auto op : members)
        bodySum += zen4OpBodyTicks(op);
    if (bodySum <= 0.0)
        bodySum = static_cast<double>(staticCost);
    bodySum *= megaNodeBodyScale(*data_, members);
    const double p = (mode == cost::ExecutionMode::DirectFastPure) ? 1.0 : std::clamp(sum.wakeBlend, 0.0, 1.0);
    st.dispatchTicks = (mode == cost::ExecutionMode::DirectFastPure) ? 0.0 : (p * data_->hwPriors.dispatchStepTicks);
    st.bodyTicks = p * bodySum;
    st.meanTicks = st.dispatchTicks + st.bodyTicks;
    st.varianceTicks = p * (1.0 - p) * bodySum * bodySum;
    return st;
}

std::size_t Model::nodeScenarioWeights(std::uint64_t staticCost,
                                       std::span<const core::OperationId> members,
                                       std::span<std::uint64_t> out,
                                       cost::ExecutionMode mode) const noexcept
{
    if (!data_ || data_->scenarioCount == 0 || out.empty())
        return 0;
    const std::size_t k = std::min(out.size(), data_->scenarioCount);

    // Wave 5.1 portable correlated scenario path:
    // - P0.20: Execution-region demand (full companion body execution on active EventDriven boxes;
    //          per-op guarded sum on GuardedGroup; unconditional body on DirectFastPure).
    // - P1.01/P1.02: Pure local body invariance (NO topoScale, NO CCD-dependent dispatch multiplier:
    //          localBody8 == localBody64 strictly!).
    // - P0.17/P0.18: Transparently falls back to canonical foldedNeed() if stale after fold/clone.
    if (data_->hasPortableScenarios && data_->portableWordsPerOp > 0) {
        std::array<double, 256> stackBuf{};
        std::vector<double> heapBuf;
        double* guardedAcc = stackBuf.data();
        if (k > stackBuf.size()) {
            heapBuf.assign(k, 0.0);
            guardedAcc = heapBuf.data();
        } else {
            std::fill_n(guardedAcc, k, 0.0);
        }

        const std::size_t wpo = data_->portableWordsPerOp;
        std::array<Word, 4> stackUnion{};
        std::vector<Word> heapUnion;
        Word* uMask = stackUnion.data();
        if (wpo > stackUnion.size()) {
            heapUnion.assign(wpo, 0);
            uMask = heapUnion.data();
        } else {
            std::fill_n(uMask, wpo, Word{0});
        }

        const bool stale = portableScenariosStale();
        const bool needGuardedPerOp = (mode == cost::ExecutionMode::GuardedGroup);
        std::size_t evOpCount = 0;
        if (!needGuardedPerOp && mode == cost::ExecutionMode::EventDriven && !data_->opIsEventOp.empty()) {
            for (const auto op : members) {
                const auto id = data_->operations.find(data_->graph, op);
                if (id && id < data_->opIsEventOp.size() && data_->opIsEventOp[id]) {
                    if (++evOpCount >= 2)
                        break;
                }
            }
        }
        const bool guardMultiEv = (!needGuardedPerOp && mode == cost::ExecutionMode::EventDriven && evOpCount >= 2);
        bool anyKnown = false;
        double regionBodyTicks = 0.0;
        double combBodyTicks = 0.0;
        double evOpTotalCount = 0.0;
        double unmodeledIdleBody = 0.0;

        for (const auto op : members) {
            const auto id = data_->operations.find(data_->graph, op);
            if (!id)
                continue;
            anyKnown = true;
            const double opTicks = calibratedBodyTicks(op);
            regionBodyTicks += opTicks;
            const bool isEv = guardMultiEv && id < data_->opIsEventOp.size() && data_->opIsEventOp[id] != 0;
            if (guardMultiEv) {
                if (isEv) evOpTotalCount += 1.0;
                else combBodyTicks += opTicks;
            }

            if (mode == cost::ExecutionMode::DirectFastPure)
                continue;

            const bool accumPerOp = needGuardedPerOp || isEv;
            bool opAnyActive = false;
            if (!stale && id < data_->portableOpRow.size()) {
                const auto row = data_->portableOpRow[id];
                if (row != Data::noScenarioRow) {
                    const Word* bits = data_->portableOpBits.data() + static_cast<std::size_t>(row) * wpo;
                    for (std::size_t wi = 0; wi < wpo; ++wi) {
                        Word m = bits[wi];
                        if (m == 0)
                            continue;
                        opAnyActive = true;
                        uMask[wi] |= m;
                        if (accumPerOp) {
                            const std::size_t baseS = wi * 64;
                            while (m) {
                                const std::size_t s = baseS + static_cast<std::size_t>(std::countr_zero(m));
                                if (s < k)
                                    guardedAcc[s] += opTicks;
                                m &= m - 1;
                            }
                        }
                    }
                }
            } else {
                // Live canonical foldedNeed() evaluation when stale after foldEventNeeds()/clone.
                const auto bv = foldedNeed(op);
                if (!bv.words.empty()) {
                    const EventNeeds* curEv = eventNeeds_.get();
                    const bool fromEvNeeds = (curEv && id < curEv->rows.offsets.size() &&
                                              curEv->rows.offsets[id] != EventNeeds::unchanged);
                    const bool isEvOp = fromEvNeeds || (id < data_->opIsEventOp.size() && data_->opIsEventOp[id] != 0);
                    std::uint32_t cachedWordIdx = std::numeric_limits<std::uint32_t>::max();
                    Word cachedWord = 0;
                    for (std::size_t s = 0; s < k; ++s) {
                        const auto& sl = data_->portableSlots[s];
                        if (sl.wordIdx >= bv.words.size())
                            continue;
                        if (sl.wordIdx != cachedWordIdx) {
                            cachedWordIdx = sl.wordIdx;
                            Word w = bv.words[sl.wordIdx];
                            if (!isEvOp && w != 0 && sl.workloadIdx < data_->workloads.size() &&
                                data_->workloads[sl.workloadIdx].validRising > 0 &&
                                sl.wordIdx < data_->risingPhaseWords.size()) {
                                const Word hit = data_->risingPhaseWords[sl.wordIdx];
                                if (hit != 0) {
                                    if (sl.wordIdx < data_->validTransWords.size())
                                        w &= data_->validTransWords[sl.wordIdx];
                                    const Word missed = ~hit;
                                    w = hit & (w | (missed + (w & missed)));
                                }
                            }
                            cachedWord = w;
                        }
                        if (((cachedWord >> sl.bitPos) & Word{1}) != 0) {
                            opAnyActive = true;
                            uMask[s / 64] |= (Word{1} << (s % 64));
                            if (accumPerOp)
                                guardedAcc[s] += opTicks;
                        }
                    }
                }
            }

            if (!opAnyActive && id < data_->opModeled.size() && data_->opModeled[id] == 0) {
                // Phase-5 P5A: Do NOT inject 0.05*opTicks phantom weight onto verified-dead wide/sys ops
                // (wakeProb <= 1e-6). Bool-diff already tracks enable/lower-2048b toggles for wide ops!
                const double wp = wakeProb(op);
                if (wp > 1e-6)
                    unmodeledIdleBody += opTicks * std::min(0.25, wp);
            }
        }

        if (!anyKnown) {
            const auto fb = std::max<std::uint64_t>(1, summarizeNode(staticCost, members).balancedWeight);
            std::fill_n(out.data(), k, fb);
            return k;
        }

        const double megaScale = megaNodeBodyScale(*data_, members);
        regionBodyTicks *= megaScale;
        if (needGuardedPerOp && megaScale != 1.0) {
            for (std::size_t s = 0; s < k; ++s)
                guardedAcc[s] *= megaScale;
        }

        // Pure local dispatch & body costs: strictly topology-invariant (localBody8 == localBody64)!
        const double dispatchTicks = data_->hwPriors.dispatchStepTicks;
        constexpr double idleFloor = 1.0;

        if (mode == cost::ExecutionMode::DirectFastPure) {
            const auto directVal = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::llround(regionBodyTicks)));
            std::fill_n(out.data(), k, directVal);
            return k;
        }

        for (std::size_t s = 0; s < k; ++s) {
            const bool active = ((uMask[s / 64] >> (s % 64)) & Word{1}) != 0;
            double ticks = 0.0;
            if (active) {
                const double body = needGuardedPerOp
                    ? (guardedAcc[s] + unmodeledIdleBody)
                    : (guardMultiEv
                           ? (combBodyTicks + guardedAcc[s] + 0.4 * evOpTotalCount + unmodeledIdleBody)
                           : regionBodyTicks);
                ticks = dispatchTicks + body;
            } else {
                ticks = idleFloor + unmodeledIdleBody;
            }
            out[s] = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::llround(ticks)));
        }
        return k;
    }

    const std::uint64_t fallback = summarizeNode(staticCost, members).balancedWeight;

    std::array<double, 256> stackBuf{};
    std::vector<double> heapBuf;
    double* acc = stackBuf.data();
    if (k > stackBuf.size()) {
        heapBuf.assign(k, 0.0);
        acc = heapBuf.data();
    } else {
        std::fill_n(acc, k, 0.0);
    }

    bool anyMeas = false;
    const std::size_t stride = data_->scenarioCount;
    for (const auto op : members) {
        const auto id = data_->operations.find(data_->graph, op);
        if (!id || id >= data_->opRdtscRoot.size())
            continue;
        const auto root = data_->opRdtscRoot[id];
        if (root >= data_->opScenarioRow.size())
            continue;
        const auto rowIdx = data_->opScenarioRow[root];
        if (rowIdx == Data::noScenarioRow)
            continue;
        const double invCnt = 1.0 / static_cast<double>(std::max<std::uint32_t>(1, data_->opRdtscCloneCount[root]));
        const float* row = data_->scenarioTicks.data() + static_cast<std::size_t>(rowIdx) * stride;
        for (std::size_t s = 0; s < k; ++s)
            acc[s] += static_cast<double>(row[s]) * invCnt;
        anyMeas = true;
    }

    if (!anyMeas) {
        std::fill_n(out.data(), k, std::max<std::uint64_t>(1, fallback));
        return k;
    }

    const double beta = data_->scenarioBlend;
    const double reg = (1.0 - beta) * static_cast<double>(fallback);
    const double floorTicks = 0.002 * static_cast<double>(staticCost);
    for (std::size_t s = 0; s < k; ++s) {
        const double w = std::max(beta * acc[s] + reg, floorTicks);
        out[s] = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::llround(w)));
    }
    return k;
}

ScenarioLoadStats Model::loadScenarioWeights(const core::Graph& graph, const std::filesystem::path& path,
                                             double blend, bool allowCrossTopology)
{
    if (!data_)
        throw std::runtime_error("Cannot load scenario weights into an empty guide model");
    if (graph.id() != data_->graph)
        throw std::runtime_error("Scenario weights graph does not match guide model graph");
    if (blend < 0.0 || blend > 1.0)
        throw std::invalid_argument("Scenario blend must be in [0, 1]");

    std::ifstream in(path);
    if (!in)
        invalidFile(path, "cannot open scenario weights file");

    std::size_t K = 0;
    std::vector<std::string> workloads;
    std::vector<double> explicitWeights;
    TsvTopologyTag topoTag;
    std::unordered_map<std::string, std::vector<float>> stateVecs;
    std::unordered_map<std::string, std::vector<float>> readStateVecs;
    std::unordered_map<std::string, std::vector<float>> dpiVecs;
    std::unordered_map<std::string, std::vector<float>> valSymVecs;
    std::unordered_map<std::uint32_t, std::vector<float>> valIdxVecs;

    ScenarioLoadStats stats;
    std::string line;
    std::size_t lineNo = 0;
    std::vector<float> tmpRow;

    const auto accumVec = [&](auto& map, const auto& key, const std::vector<float>& vals) {
        auto [it, inserted] = map.try_emplace(key);
        if (inserted) {
            it->second = vals;
        } else {
            for (std::size_t s = 0; s < K; ++s)
                it->second[s] += vals[s];
        }
    };

    while (std::getline(in, line)) {
        ++lineNo;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty())
            continue;
        if (line[0] == '#') {
            parseTopologyComment(line, topoTag);
            if (line.starts_with("#weights ")) {
                std::string_view rest(line.data() + 9, line.size() - 9);
                explicitWeights.clear();
                while (!rest.empty()) {
                    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t'))
                        rest.remove_prefix(1);
                    if (rest.empty())
                        break;
                    const auto sp = rest.find_first_of(" \t");
                    const auto tok = (sp == std::string_view::npos) ? rest : rest.substr(0, sp);
                    std::string copy(tok);
                    char* end = nullptr;
                    const double w = std::strtod(copy.c_str(), &end);
                    if (end == copy.c_str() || *end != '\0' || !std::isfinite(w) || w <= 0.0)
                        invalidFile(path, "invalid #weights value at line " + std::to_string(lineNo));
                    explicitWeights.push_back(w);
                    if (sp == std::string_view::npos)
                        break;
                    rest.remove_prefix(sp + 1);
                }
            }
            if (line.starts_with("#scenarios ")) {
                if (K != 0)
                    invalidFile(path, "duplicate #scenarios header at line " + std::to_string(lineNo));
                std::string_view rest(line.data() + 11, line.size() - 11);
                std::vector<std::string_view> toks;
                while (!rest.empty()) {
                    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t'))
                        rest.remove_prefix(1);
                    if (rest.empty())
                        break;
                    const auto sp = rest.find_first_of(" \t");
                    toks.push_back(sp == std::string_view::npos ? rest : rest.substr(0, sp));
                    if (sp == std::string_view::npos)
                        break;
                    rest.remove_prefix(sp + 1);
                }
                if (toks.empty() || !parseNumber(toks[0], K) || K == 0)
                    invalidFile(path, "invalid #scenarios K header at line " + std::to_string(lineNo));
                workloads.clear();
                workloads.reserve(K);
                for (std::size_t i = 1; i < toks.size(); ++i)
                    workloads.emplace_back(toks[i]);
                if (workloads.empty()) {
                    workloads.assign(K, "default");
                } else if (workloads.size() != K) {
                    invalidFile(path, "#scenarios workload count does not match K at line " + std::to_string(lineNo));
                }
                tmpRow.resize(K);
            }
            continue;
        }
        if (K == 0)
            invalidFile(path, "missing #scenarios header before data at line " + std::to_string(lineNo));

        const auto t1 = line.find('\t');
        const auto t2 = (t1 == std::string::npos) ? std::string::npos : line.find('\t', t1 + 1);
        if (t1 == std::string::npos || t2 == std::string::npos)
            invalidFile(path, "invalid scenario TSV row at line " + std::to_string(lineNo));
        const std::string_view kind(line.data(), t1);
        const std::string_view key(line.data() + t1 + 1, t2 - t1 - 1);
        const std::string_view valsSv(line.data() + t2 + 1);

        // Parse K comma-separated non-negative numbers.
        std::size_t col = 0;
        std::size_t pos = 0;
        bool anyPos = false;
        while (pos <= valsSv.size() && col < K) {
            const auto comma = valsSv.find(',', pos);
            const auto len = (comma == std::string_view::npos) ? (valsSv.size() - pos) : (comma - pos);
            const std::string_view field = valsSv.substr(pos, len);
            double v = 0.0;
            if (!field.empty() && field.find('.') == std::string_view::npos &&
                field.find('e') == std::string_view::npos && field.find('E') == std::string_view::npos) {
                std::size_t iv = 0;
                if (!parseNumber(field, iv))
                    invalidFile(path, "invalid scenario integer at line " + std::to_string(lineNo));
                v = static_cast<double>(iv);
            } else {
                std::string copy(field);
                char* end = nullptr;
                v = std::strtod(copy.c_str(), &end);
                if (end == copy.c_str() || *end != '\0' || !std::isfinite(v) || v < 0.0)
                    invalidFile(path, "invalid scenario float at line " + std::to_string(lineNo));
            }
            tmpRow[col++] = static_cast<float>(v);
            if (v > 0.0)
                anyPos = true;
            if (comma == std::string_view::npos)
                break;
            pos = comma + 1;
        }
        if (col != K)
            invalidFile(path, "scenario column count mismatch at line " + std::to_string(lineNo));
        ++stats.entriesParsed;
        if (!anyPos)
            continue;

        if (kind == "S") {
            accumVec(stateVecs, std::string(key), tmpRow);
        } else if (kind == "R") {
            accumVec(readStateVecs, std::string(key), tmpRow);
        } else if (kind == "D") {
            accumVec(dpiVecs, std::string(key), tmpRow);
        } else if (kind == "V") {
            accumVec(valSymVecs, std::string(key), tmpRow);
        } else if (kind == "I") {
            std::size_t idx = 0;
            if (!parseNumber(key, idx) || idx > std::numeric_limits<std::uint32_t>::max())
                invalidFile(path, "invalid value index at line " + std::to_string(lineNo));
            accumVec(valIdxVecs, static_cast<std::uint32_t>(idx), tmpRow);
        } else {
            invalidFile(path, "unknown scenario key kind '" + std::string(kind) + "' at line " + std::to_string(lineNo));
        }
    }

    if (K == 0)
        invalidFile(path, "scenario weights file contained no #scenarios header");
    verifyTsvTopologyCompatible(path, topoTag, data_->targetTopology, allowCrossTopology);
    if (!explicitWeights.empty() && explicitWeights.size() != K)
        invalidFile(path, "#weights count does not match #scenarios K");

    if (data_.use_count() > 1)
        data_ = std::make_shared<Data>(*data_);
    auto& data = *data_;
    const std::size_t numOps = data.needed.offsets.size();
    if (data.opRdtscRoot.size() != numOps) {
        data.opRdtscRoot.resize(numOps);
        for (std::size_t i = 0; i < numOps; ++i)
            data.opRdtscRoot[i] = static_cast<std::uint32_t>(i);
        data.opRdtscCloneCount.assign(numOps, 1);
    }

    std::vector<std::uint32_t> opRow(numOps, Data::noScenarioRow);
    std::vector<float> flatTicks;
    const auto addScaled = [&](std::uint32_t ord, const std::vector<float>& src, double scale) {
        if (!ord || ord >= numOps)
            return;
        std::uint32_t r = opRow[ord];
        if (r == Data::noScenarioRow) {
            r = static_cast<std::uint32_t>(flatTicks.size() / K);
            opRow[ord] = r;
            flatTicks.resize(flatTicks.size() + K, 0.0f);
        }
        float* dst = flatTicks.data() + static_cast<std::size_t>(r) * K;
        const float fScale = static_cast<float>(scale);
        for (std::size_t s = 0; s < K; ++s)
            dst[s] += src[s] * fScale;
    };

    // 1. Written states (S) — conserved across multi-port writers.
    if (!stateVecs.empty()) {
        std::unordered_map<std::string, std::size_t> cntMap;
        std::vector<std::pair<std::uint32_t, std::string>> ops;
        for (const auto op : graph.operations()) {
            if (!sim::isWriter(graph.opKind(op)))
                continue;
            const auto target = sim::writerTarget(graph, op);
            if (!target)
                continue;
            const auto symId = graph.operationSymbol(target);
            if (!symId.valid())
                continue;
            const std::string symStr(graph.symbolText(symId));
            if (!stateVecs.contains(symStr))
                continue;
            const auto ord = data.operations.find(data.graph, op);
            if (!ord || ord >= numOps)
                continue;
            ++cntMap[symStr];
            ops.emplace_back(ord, symStr);
        }
        for (const auto& [ord, symStr] : ops)
            addScaled(ord, stateVecs[symStr], 1.0 / static_cast<double>(cntMap[symStr]));
        stats.stateMatches = cntMap.size();
    }

    // 2. Read states (R) — conserved across multi-reader ports.
    if (!readStateVecs.empty()) {
        std::unordered_map<std::string, std::size_t> cntMap;
        std::vector<std::pair<std::uint32_t, std::string>> ops;
        for (const auto op : graph.operations()) {
            const auto kind = graph.opKind(op);
            if (kind != grh::op::registerReadPort && kind != grh::op::registerReadArrayPort &&
                kind != grh::op::latchReadPort)
                continue;
            const auto target = partition::stateDeclaration(graph, op);
            if (!target)
                continue;
            const auto symId = graph.operationSymbol(target);
            if (!symId.valid())
                continue;
            const std::string symStr(graph.symbolText(symId));
            if (!readStateVecs.contains(symStr))
                continue;
            const auto ord = data.operations.find(data.graph, op);
            if (!ord || ord >= numOps)
                continue;
            ++cntMap[symStr];
            ops.emplace_back(ord, symStr);
        }
        for (const auto& [ord, symStr] : ops)
            addScaled(ord, readStateVecs[symStr], 1.0 / static_cast<double>(cntMap[symStr]));
        stats.readStateMatches = cntMap.size();
    }

    // 3. DPI / op symbols (D) — skipping declarations.
    if (!dpiVecs.empty()) {
        std::unordered_map<std::string, std::size_t> cntMap;
        std::vector<std::pair<std::uint32_t, std::string>> ops;
        const auto lookupDpi = [&](std::string_view cand) -> std::string {
            if (cand.empty())
                return {};
            if (dpiVecs.contains(std::string(cand)))
                return std::string(cand);
            const auto dollar = cand.rfind('$');
            if (dollar != std::string_view::npos && dollar + 1 < cand.size()) {
                std::string tail(cand.substr(dollar + 1));
                if (dpiVecs.contains(tail))
                    return tail;
            }
            return {};
        };
        for (const auto op : graph.operations()) {
            const auto kind = graph.opKind(op);
            if (kind == grh::op::dpicImport ||
                (graph.opOperands(op).empty() && graph.opResults(op).empty()))
                continue;
            const auto ord = data.operations.find(data.graph, op);
            if (!ord || ord >= numOps)
                continue;
            std::string matchedKey;
            if (kind == sim::op::dpicCall || kind == grh::op::dpicCall) {
                if (const auto targetName = graph.opAttrRange(op).find("targetImportSymbol")) {
                    const auto s = targetName->value().asString();
                    if (!s.empty()) {
                        matchedKey = lookupDpi(s);
                        if (matchedKey.empty()) {
                            if (const auto imp = graph.findOperation(s)) {
                                if (const auto cName = graph.opAttrRange(imp).find("cName")) {
                                    const auto cs = cName->value().asString();
                                    if (!cs.empty())
                                        matchedKey = lookupDpi(cs);
                                }
                            }
                        }
                    }
                }
            }
            if (matchedKey.empty()) {
                if (const auto opSym = graph.operationSymbol(op); opSym.valid())
                    matchedKey = lookupDpi(graph.symbolText(opSym));
            }
            if (!matchedKey.empty()) {
                ++cntMap[matchedKey];
                ops.emplace_back(ord, std::move(matchedKey));
            }
        }
        for (const auto& [ord, key] : ops)
            addScaled(ord, dpiVecs[key], 1.0 / static_cast<double>(cntMap[key]));
        stats.dpiMatches = cntMap.size();
    }

    // 4. Value symbols (V) and indices (I).
    if (!valSymVecs.empty() || !valIdxVecs.empty()) {
        for (const auto val : graph.values()) {
            const auto defOp = graph.valueDef(val);
            if (!defOp)
                continue;
            const auto ord = data.operations.find(data.graph, defOp);
            if (!ord || ord >= numOps)
                continue;
            bool matched = false;
            if (!valSymVecs.empty()) {
                if (const auto symId = graph.valueSymbol(val); symId.valid()) {
                    const std::string symStr(graph.symbolText(symId));
                    if (const auto it = valSymVecs.find(symStr); it != valSymVecs.end()) {
                        addScaled(ord, it->second, 1.0);
                        matched = true;
                    }
                }
            }
            if (!valIdxVecs.empty()) {
                if (const auto it = valIdxVecs.find(val.index); it != valIdxVecs.end()) {
                    addScaled(ord, it->second, 1.0);
                    matched = true;
                }
            }
            if (matched)
                ++stats.valueMatches;
        }
    }

    const std::size_t numRows = flatTicks.size() / K;
    double meanSum = 0.0;
    for (std::size_t r = 0; r < numRows; ++r) {
        double rowSum = 0.0;
        const float* row = flatTicks.data() + r * K;
        for (std::size_t s = 0; s < K; ++s)
            rowSum += static_cast<double>(row[s]);
        meanSum += rowSum / static_cast<double>(K);
    }

    // If scalar RDTSC weights weren't loaded separately, seed opRdtscTicks from scenario means!
    if (!data.hasRdtscWeights && numRows > 0) {
        data.opRdtscTicks.assign(numOps, 0.0f);
        double sumAllBase = 0.0;
        for (const auto op : graph.operations()) {
            const auto ord = data.operations.find(data.graph, op);
            if (!ord || ord >= numOps)
                continue;
            sumAllBase += expectedOpCost(op);
            if (opRow[ord] != Data::noScenarioRow) {
                const float* row = flatTicks.data() + static_cast<std::size_t>(opRow[ord]) * K;
                double sSum = 0.0;
                for (std::size_t s = 0; s < K; ++s)
                    sSum += static_cast<double>(row[s]);
                data.opRdtscTicks[ord] = static_cast<float>(sSum / static_cast<double>(K));
            }
        }
        data.rdtscModelToTickScale =
            (meanSum > 0.0 && sumAllBase > 0.0) ? std::clamp(meanSum / sumAllBase, 0.25, 1.0) : 1.0;
        data.rdtscBlend = blend;
        data.hasRdtscWeights = true;
    }

    data.scenarioCount = K;
    data.scenarioWorkloads = std::move(workloads);
    if (explicitWeights.size() == K) {
        double wSum = 0.0;
        for (const double w : explicitWeights)
            wSum += w;
        for (double& w : explicitWeights)
            w /= wSum;
        data.scenarioWorkloadWeights = std::move(explicitWeights);
    } else {
        data.scenarioWorkloadWeights.assign(K, 1.0 / static_cast<double>(K));
    }
    data.hasPortableScenarios = false;
    data.portableDirty = false;
    data.opScenarioRow = std::move(opRow);
    data.scenarioTicks = std::move(flatTicks);
    data.scenarioBlend = blend;
    ++data.costEpoch.semanticEpoch;

    stats.scenarioCount = K;
    stats.opsWeighted = numRows;
    stats.meanTotalTicks = meanSum;
    return stats;
}

std::uint64_t Model::calibratedNodeWeight(std::uint64_t staticCost,
                                          std::span<const core::OperationId> members,
                                          double coldFloor) const noexcept
{
    return summarizeNode(staticCost, members, coldFloor).balancedWeight;
}

std::uint64_t Model::calibratedBoundaryWeight(core::ValueId boundaryValue, std::size_t fanout,
                                              bool applyFanoutFactor) const noexcept
{
    if (isConstantValue(boundaryValue))
        return 0;
    double base = 1000.0;
    if (data_) {
        const double cRob = robustToggleProb(boundaryValue);
        base = std::max(1.0, std::round(1000.0 * cRob));
    }
    if (applyFanoutFactor && fanout > 0) {
        const double factor = 1.0 + 0.25 * std::min(8.0, std::log2(1.0 + static_cast<double>(fanout)));
        base *= factor;
    }
    return std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::llround(base)));
}

std::uint64_t Model::calibratedStateWeight(core::OperationId stateDecl) const noexcept
{
    const double sc = stateChangeProb(stateDecl);
    return std::max<std::uint64_t>(2, static_cast<std::uint64_t>(std::llround(20.0 + 1000.0 * sc)));
}

GuardScore Model::odcGuardScore(const core::Graph& graph, core::ValueId signal) const noexcept
{
    GuardScore score;
    score.signal = signal;
    if (!data_ || !signal || isConstantValue(signal))
        return score;
    score.trueProb = trueProb(signal);
    score.toggleProb = toggleProb(signal);
    const bool dominantZero = score.trueProb <= 0.5;
    const auto cond = tru(signal);
    const auto words = data_->needed.wordsPerRow;
    if (cond.words.empty() || words == 0)
        return score;

    const auto viewOp = [&](std::uint32_t id) noexcept -> BitView {
        if (eventNeeds_ && id < eventNeeds_->rows.offsets.size() &&
            eventNeeds_->rows.offsets[id] != EventNeeds::unchanged)
            return eventNeeds_->rows.view(id);
        if (data_->source == ModelSource::BoolDiff &&
            id < data_->boolDiffOpFolded.offsets.size() &&
            data_->boolDiffOpFolded.offsets[id] != Data::unchanged)
            return data_->boolDiffOpFolded.view(id);
        return data_->needed.view(id);
    };

    double saving = 0.0;
    for (const auto user : graph.valueUsers(signal)) {
        const auto kind = graph.opKind(user.operation);
        bool isMuxSel = (kind == grh::op::mux && user.operandIndex == 0);
        bool isWriteEn = false;
        if (sim::isWriter(kind)) {
            const std::size_t enIdx = (kind == sim::op::latchWritePort) ? 0 : 1;
            isWriteEn = (user.operandIndex == enIdx);
        }
        if (!isMuxSel && !isWriteEn)
            continue;
        if (isMuxSel)
            ++score.muxUses;
        else
            ++score.writeUses;

        const auto opId = data_->operations.find(data_->graph, user.operation);
        if (!opId)
            continue;
        const auto wake = viewOp(opId);
        const bool checkZero = isWriteEn ? true : dominantZero;
        double wastedProb = 0.0;
        if (data_->source == ModelSource::BoolDiff && !data_->workloads.empty()) {
            double wSum = 0.0;
            for (const auto& wl : data_->workloads) {
                std::size_t hits = 0;
                for (std::size_t i = 0; i < wl.wordCount; ++i) {
                    const Word g = cond.words[wl.wordBegin + i];
                    const Word inactive = checkZero ? ~g : g;
                    hits += std::popcount(wake.words[wl.wordBegin + i] & inactive);
                }
                const double p = wl.validTransitions > 0
                    ? static_cast<double>(hits) / static_cast<double>(wl.validTransitions)
                    : 0.0;
                wastedProb += wl.weight * p;
                wSum += wl.weight;
            }
            if (wSum > 0.0)
                wastedProb /= wSum;
        } else {
            const std::size_t hits = checkZero ? countAndNot(wake, cond) : countAnd(wake, cond);
            wastedProb = frequency(hits, sampleCount());
        }
        saving += static_cast<double>(size(user.operation)) * wastedProb;
    }
    score.estimatedSaving = saving;
    return score;
}

std::vector<GuardScore> Model::rankOdcGuards(const core::Graph& graph, std::size_t limit,
                                             double maxMinorityProb) const
{
    std::vector<GuardScore> ranked;
    if (!data_ || limit == 0)
        return ranked;
    for (const auto value : graph.values()) {
        if (graph.valueType(value) != core::ValueType::Logic || graph.valueWidth(value) != 1 ||
            !graph.valueShape(value).empty() || isConstantValue(value))
            continue;
        const double q = trueProb(value);
        if (q > maxMinorityProb && q < 1.0 - maxMinorityProb)
            continue;
        auto sc = odcGuardScore(graph, value);
        if (sc.muxUses + sc.writeUses >= 2 && sc.estimatedSaving > 0.0)
            ranked.push_back(sc);
    }
    std::ranges::stable_sort(ranked, [](const GuardScore& a, const GuardScore& b) {
        if (a.estimatedSaving != b.estimatedSaving)
            return a.estimatedSaving > b.estimatedSaving;
        return a.signal.index < b.signal.index;
    });
    if (ranked.size() > limit)
        ranked.resize(limit);
    return ranked;
}

void Model::batchTrueProb(std::span<const core::ValueId> values, std::span<double> out) const noexcept
{
    const std::size_t n = std::min(values.size(), out.size());
    for (std::size_t i = 0; i < n; ++i)
        out[i] = trueProb(values[i]);
}

void Model::batchToggleProb(std::span<const core::ValueId> values, std::span<double> out) const noexcept
{
    const std::size_t n = std::min(values.size(), out.size());
    for (std::size_t i = 0; i < n; ++i)
        out[i] = toggleProb(values[i]);
}

std::vector<GuardScore> Model::batchOdcGuardScores(const core::Graph& graph,
                                                   std::span<const core::ValueId> signals) const
{
    std::vector<GuardScore> out;
    out.reserve(signals.size());
    for (const auto sig : signals)
        out.push_back(odcGuardScore(graph, sig));
    return out;
}

std::vector<HotSupernode> Model::rankHotSupernodes(std::span<const std::uint64_t> staticCosts,
                                                   std::span<const std::uint32_t> memberOffsets,
                                                   std::span<const core::OperationId> memberOps,
                                                   std::size_t limit) const
{
    std::vector<HotSupernode> ranked;
    const std::size_t n = staticCosts.size();
    if (n == 0 || limit == 0 || memberOffsets.size() < n + 1)
        return ranked;
    ranked.reserve(n);
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(n); ++i) {
        const std::size_t beg = memberOffsets[i];
        const std::size_t end = memberOffsets[i + 1];
        if (beg > end || end > memberOps.size())
            continue;
        const auto members = memberOps.subspan(beg, end - beg);
        const auto summary = summarizeNode(staticCosts[i], members);
        double fwSum = 0.0;
        double wakeSum = 0.0;
        for (const auto op : members) {
            const double wp = wakeProb(op);
            wakeSum += wp;
            fwSum += falseWakeupProb(op);
        }
        const double fwRate = wakeSum > 0.0 ? std::clamp(fwSum / wakeSum, 0.0, 1.0) : 0.0;
        ranked.push_back({
            i,
            staticCosts[i],
            summary.wakeBlend,
            summary.wakeRobust,
            summary.expectedCost,
            fwRate,
        });
    }
    const std::size_t keep = std::min(limit, ranked.size());
    std::ranges::partial_sort(ranked, ranked.begin() + static_cast<std::ptrdiff_t>(keep),
                              [](const HotSupernode& a, const HotSupernode& b) {
                                  if (a.expectedCost != b.expectedCost)
                                      return a.expectedCost > b.expectedCost;
                                  return a.nodeIndex < b.nodeIndex;
                              });
    ranked.resize(keep);
    return ranked;
}

DagLevelSummary computeDynamicLevels(std::span<const std::uint64_t> nodeWeights,
                                     std::span<const std::uint32_t> edgeOffsets,
                                     std::span<const std::uint32_t> edgeTargets,
                                     std::span<const std::uint64_t> edgeLatencies)
{
    DagLevelSummary out;
    const std::size_t n = nodeWeights.size();
    if (n == 0)
        return out;
    if (edgeOffsets.size() != n + 1 || edgeOffsets.back() != edgeTargets.size())
        throw std::invalid_argument("Invalid CSR edgeOffsets in computeDynamicLevels");
    if (!edgeLatencies.empty() && edgeLatencies.size() != edgeTargets.size())
        throw std::invalid_argument("Mismatched edgeLatencies size in computeDynamicLevels");

    out.tLevel.assign(n, 0);
    out.bLevel.assign(n, 0);
    std::vector<std::uint32_t> indeg(n, 0);
    for (std::size_t u = 0; u < n; ++u) {
        out.totalCost += nodeWeights[u];
        for (std::uint32_t e = edgeOffsets[u]; e < edgeOffsets[u + 1]; ++e) {
            const std::uint32_t v = edgeTargets[e];
            if (v >= n)
                throw std::invalid_argument("Out-of-range edge target in computeDynamicLevels");
            ++indeg[v];
        }
    }

    std::vector<std::uint32_t> order;
    order.reserve(n);
    for (std::uint32_t u = 0; u < static_cast<std::uint32_t>(n); ++u) {
        if (indeg[u] == 0)
            order.push_back(u);
    }
    for (std::size_t i = 0; i < order.size(); ++i) {
        const std::uint32_t u = order[i];
        const std::uint64_t base = out.tLevel[u] + nodeWeights[u];
        for (std::uint32_t e = edgeOffsets[u]; e < edgeOffsets[u + 1]; ++e) {
            const std::uint32_t v = edgeTargets[e];
            const std::uint64_t lat = edgeLatencies.empty() ? 0 : edgeLatencies[e];
            if (base + lat > out.tLevel[v])
                out.tLevel[v] = base + lat;
            if (--indeg[v] == 0)
                order.push_back(v);
        }
    }
    if (order.size() != n)
        throw std::invalid_argument("Cyclic DAG passed to computeDynamicLevels");

    std::vector<std::uint32_t> nextOnCp(n, std::numeric_limits<std::uint32_t>::max());
    std::uint32_t cpStart = 0;
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        const std::uint32_t u = *it;
        std::uint64_t bestSucc = 0;
        std::uint32_t bestV = std::numeric_limits<std::uint32_t>::max();
        for (std::uint32_t e = edgeOffsets[u]; e < edgeOffsets[u + 1]; ++e) {
            const std::uint32_t v = edgeTargets[e];
            const std::uint64_t lat = edgeLatencies.empty() ? 0 : edgeLatencies[e];
            const std::uint64_t cand = lat + out.bLevel[v];
            if (cand > bestSucc || (cand == bestSucc && v < bestV)) {
                bestSucc = cand;
                bestV = v;
            }
        }
        out.bLevel[u] = nodeWeights[u] + bestSucc;
        nextOnCp[u] = bestV;
        if (out.bLevel[u] > out.criticalPathCost ||
            (out.bLevel[u] == out.criticalPathCost && u < cpStart)) {
            out.criticalPathCost = out.bLevel[u];
            cpStart = u;
        }
    }

    for (std::uint32_t cur = cpStart; cur != std::numeric_limits<std::uint32_t>::max(); cur = nextOnCp[cur])
        out.criticalPathNodes.push_back(cur);
    return out;
}

std::string modelSessionKey(const core::Graph& graph)
{
    const auto id = graph.id();
    return "grhsim.guide.model/" + std::to_string(graph.owner().instanceId()) + "/" +
           std::to_string(id.index) + "/" + std::to_string(id.generation);
}

namespace {

class DinicMinCut {
public:
    struct Edge {
        std::uint32_t to;
        std::uint32_t rev;
        std::int64_t cap;
    };

    explicit DinicMinCut(std::uint32_t n) : adj_(n), level_(n, -1), ptr_(n, 0) {}

    void addEdge(std::uint32_t u, std::uint32_t v, std::int64_t cap)
    {
        if (cap <= 0 || u == v)
            return;
        const auto fwd = static_cast<std::uint32_t>(adj_[u].size());
        const auto bwd = static_cast<std::uint32_t>(adj_[v].size());
        adj_[u].push_back({v, bwd, cap});
        adj_[v].push_back({u, fwd, 0});
    }

    std::int64_t maxFlow(std::uint32_t s, std::uint32_t t)
    {
        std::int64_t total = 0;
        while (bfs(s, t)) {
            std::fill(ptr_.begin(), ptr_.end(), 0);
            while (const std::int64_t pushed = dfs(s, t, std::numeric_limits<std::int64_t>::max()))
                total += pushed;
        }
        return total;
    }

    std::vector<std::uint8_t> sourceSide(std::uint32_t s) const
    {
        std::vector<std::uint8_t> vis(adj_.size(), 0);
        std::queue<std::uint32_t> q;
        vis[s] = 1;
        q.push(s);
        while (!q.empty()) {
            const auto u = q.front();
            q.pop();
            for (const auto& e : adj_[u]) {
                if (e.cap > 0 && !vis[e.to]) {
                    vis[e.to] = 1;
                    q.push(e.to);
                }
            }
        }
        return vis;
    }

private:
    bool bfs(std::uint32_t s, std::uint32_t t)
    {
        std::fill(level_.begin(), level_.end(), -1);
        std::queue<std::uint32_t> q;
        level_[s] = 0;
        q.push(s);
        while (!q.empty()) {
            const auto u = q.front();
            q.pop();
            for (const auto& e : adj_[u]) {
                if (e.cap > 0 && level_[e.to] < 0) {
                    level_[e.to] = level_[u] + 1;
                    q.push(e.to);
                }
            }
        }
        return level_[t] >= 0;
    }

    std::int64_t dfs(std::uint32_t u, std::uint32_t t, std::int64_t pushed)
    {
        if (pushed == 0 || u == t)
            return pushed;
        for (std::uint32_t& cid = ptr_[u]; cid < adj_[u].size(); ++cid) {
            auto& e = adj_[u][cid];
            if (e.cap <= 0 || level_[e.to] != level_[u] + 1)
                continue;
            const std::int64_t tr = dfs(e.to, t, std::min(pushed, e.cap));
            if (tr == 0)
                continue;
            e.cap -= tr;
            adj_[e.to][e.rev].cap += tr;
            return tr;
        }
        return 0;
    }

    std::vector<std::vector<Edge>> adj_;
    std::vector<int> level_;
    std::vector<std::uint32_t> ptr_;
};

double evaluateHotEnergy(const HotClassificationProblem& problem,
                         const std::vector<cost::ExecutionMode>& modes,
                         const std::vector<cost::DeliveryKind>& delivModes,
                         double eta, double& extraCodeBytesOut)
{
    double energy = 0.0;
    double extraCode = 0.0;
    const std::size_t n = problem.nodes.size();
    for (std::size_t v = 0; v < n; ++v) {
        const auto& nd = problem.nodes[v];
        if (modes[v] == cost::ExecutionMode::EventDriven) {
            energy += nd.costEventDriven;
        } else if (modes[v] == cost::ExecutionMode::GuardedGroup) {
            energy += nd.costGuardedGroup + eta * nd.codeBytesGuarded;
            extraCode += nd.codeBytesGuarded;
        } else {
            energy += nd.costDirectFast + eta * nd.codeBytesDirect;
            extraCode += nd.codeBytesDirect;
        }
    }
    for (const auto& sf : problem.sharedFeatures) {
        const double effSaving = sf.savingTicks + eta * sf.codeByteSaving;
        if (effSaving <= 0.0 || sf.requiredConsumers.empty())
            continue;
        bool allPromoted = true;
        for (const auto v : sf.requiredConsumers) {
            if (v >= n) {
                allPromoted = false;
                break;
            }
            const bool ok = sf.requireDirect
                ? (modes[v] == cost::ExecutionMode::DirectFastPure)
                : (modes[v] != cost::ExecutionMode::EventDriven);
            if (!ok) {
                allPromoted = false;
                break;
            }
        }
        if (allPromoted) {
            extraCode -= sf.codeByteSaving;
            energy -= eta * sf.codeByteSaving;
        } else {
            energy += sf.savingTicks;
        }
    }
    for (const auto& gg : problem.guardedGroups) {
        if (gg.setupCostTicks <= 0.0 || gg.members.empty())
            continue;
        bool anyUsed = false;
        for (const auto v : gg.members) {
            if (v < n && modes[v] != cost::ExecutionMode::EventDriven) {
                anyUsed = true;
                break;
            }
        }
        if (anyUsed)
            energy += gg.setupCostTicks;
    }
    for (std::size_t e = 0; e < problem.deliveryGroups.size(); ++e) {
        const auto& dg = problem.deliveryGroups[e];
        const bool isPush = (e >= delivModes.size() || delivModes[e] == cost::DeliveryKind::Push);
        if (isPush) {
            energy += dg.pushFixedTicks;
        } else {
            energy += dg.pullFixedTicks + eta * dg.codeBytesPull;
            extraCode += dg.codeBytesPull;
        }
        const std::size_t m = std::min({dg.consumers.size(), dg.pushPerColdTicks.size(), dg.pullPerColdTicks.size()});
        for (std::size_t i = 0; i < m; ++i) {
            const auto v = dg.consumers[i];
            if (v < n && modes[v] != cost::ExecutionMode::DirectFastPure)
                energy += isPush ? dg.pushPerColdTicks[i] : dg.pullPerColdTicks[i];
        }
    }
    extraCodeBytesOut = extraCode;
    return energy;
}

} // namespace

HotClassificationSolution solveHotClassification(const HotClassificationProblem& problem,
                                                 double codeBudgetEta)
{
    HotClassificationSolution sol;
    const std::size_t n = problem.nodes.size();
    const std::size_t nFeat = problem.sharedFeatures.size();
    const std::size_t nGGrp = problem.guardedGroups.size();
    const std::size_t nDeliv = problem.deliveryGroups.size();

    sol.nodeModes.assign(n, cost::ExecutionMode::EventDriven);
    sol.deliveryModes.assign(nDeliv, cost::DeliveryKind::Push);
    sol.lagrangianEta = std::max(0.0, codeBudgetEta);
    if (n == 0)
        return sol;

    const double eta = sol.lagrangianEta;
    const double scale = (problem.capacityScale > 0.0) ? problem.capacityScale : 1000.0;
    const auto toCap = [&](double val) noexcept -> std::int64_t {
        const double scaled = std::llround(std::abs(val) * scale);
        return static_cast<std::int64_t>(std::clamp(scaled, 0.0, 1e14));
    };

    // Node layout:
    //   0 = S, 1 = T
    //   [2 .. 2+n) = h_v
    //   [2+n .. 2+2n) = z_v
    //   [2+2n .. 2+2n+nFeat) = y_g (shared feature)
    //   [2+2n+nFeat .. 2+2n+nFeat+nGGrp) = y_G (guarded group)
    //   [2+2n+nFeat+nGGrp .. +nDeliv) = s_e (delivery selector)
    const std::uint32_t S = 0;
    const std::uint32_t T = 1;
    const std::uint32_t hBase = 2;
    const std::uint32_t zBase = hBase + static_cast<std::uint32_t>(n);
    const std::uint32_t featBase = zBase + static_cast<std::uint32_t>(n);
    const std::uint32_t gGrpBase = featBase + static_cast<std::uint32_t>(nFeat);
    const std::uint32_t delivBase = gGrpBase + static_cast<std::uint32_t>(nGGrp);
    const std::uint32_t totalVerts = delivBase + static_cast<std::uint32_t>(nDeliv);

    // Accumulate unary coefficients per variable before adding finite edges,
    // plus collect finite pairwise edges and compute exact overflow-safe INF.
    std::vector<double> unary(totalVerts, 0.0);
    struct FiniteArc {
        std::uint32_t u;
        std::uint32_t v;
        std::int64_t cap;
    };
    struct InfArc {
        std::uint32_t u;
        std::uint32_t v;
    };
    std::vector<FiniteArc> finiteArcs;
    std::vector<InfArc> infArcs;
    finiteArcs.reserve(n * 3 + nFeat + nGGrp + nDeliv * 4);
    infArcs.reserve(n * 2 + nFeat * 4 + nGGrp * 4 + problem.implications.size());

    // 1. Node unary costs & ordered label constraints z_v <= h_v.
    for (std::size_t v = 0; v < n; ++v) {
        const auto& nd = problem.nodes[v];
        const double c0 = nd.costEventDriven;
        const double c1 = nd.costGuardedGroup + eta * nd.codeBytesGuarded;
        const double c2 = nd.costDirectFast + eta * nd.codeBytesDirect;
        const std::uint32_t hv = hBase + static_cast<std::uint32_t>(v);
        const std::uint32_t zv = zBase + static_cast<std::uint32_t>(v);

        unary[hv] += (c1 - c0);
        unary[zv] += (c2 - c1);

        // Ordered label implication: z_v <= h_v (arc z_v -> h_v with INF).
        infArcs.push_back({zv, hv});
        if (nd.forceDirect) {
            infArcs.push_back({S, zv});
        } else {
            if (!nd.allowDirect)
                infArcs.push_back({zv, T});
            if (!nd.allowGuarded && !nd.allowDirect) {
                infArcs.push_back({hv, T});
            } else if (!nd.allowGuarded && nd.allowDirect) {
                // Disallow (h=1, z=0) by enforcing h_v <= z_v (arc h_v -> z_v with INF).
                infArcs.push_back({hv, zv});
            }
        }
    }

    // 2. Structural implications: z_dependent <= z_prerequisite.
    for (const auto& imp : problem.implications) {
        if (imp.dependent < n && imp.prerequisite < n && imp.dependent != imp.prerequisite)
            infArcs.push_back({zBase + imp.dependent, zBase + imp.prerequisite});
    }

    // 3. Removable shared features: (w_g + eta * codeByteSaving) * (1 - prod_{v in R_g} var_v).
    for (std::size_t g = 0; g < nFeat; ++g) {
        const auto& sf = problem.sharedFeatures[g];
        const double effSaving = sf.savingTicks + eta * sf.codeByteSaving;
        if (effSaving <= 0.0 || sf.requiredConsumers.empty())
            continue;
        const std::uint32_t yg = featBase + static_cast<std::uint32_t>(g);
        const auto cap = toCap(effSaving);
        if (cap > 0) {
            finiteArcs.push_back({S, yg, cap});
            for (const auto v : sf.requiredConsumers) {
                if (v < n)
                    infArcs.push_back({yg, (sf.requireDirect ? zBase : hBase) + v});
            }
        }
    }

    // 4. Shared guarded-group setup costs: c_G * [exists v in G : h_v = 1].
    for (std::size_t g = 0; g < nGGrp; ++g) {
        const auto& gg = problem.guardedGroups[g];
        if (gg.setupCostTicks <= 0.0 || gg.members.empty())
            continue;
        const std::uint32_t yG = gGrpBase + static_cast<std::uint32_t>(g);
        const auto cap = toCap(gg.setupCostTicks);
        if (cap > 0) {
            finiteArcs.push_back({yG, T, cap});
            for (const auto v : gg.members) {
                if (v < n)
                    infArcs.push_back({hBase + v, yG});
            }
        }
    }

    // 5. Joint Push vs PullGeneration delivery groups.
    // polarity[e]: 0 = fixed Push, 1 = s_e=1 means Push, 2 = s_e=1 means Pull, 3 = fixed Pull.
    std::vector<std::uint8_t> polarity(nDeliv, 0);
    for (std::size_t e = 0; e < nDeliv; ++e) {
        const auto& dg = problem.deliveryGroups[e];
        const double pullFixedEff = dg.pullFixedTicks + eta * dg.codeBytesPull;
        const std::size_t m = std::min({dg.consumers.size(), dg.pushPerColdTicks.size(), dg.pullPerColdTicks.size()});
        if (!dg.allowPull || m == 0) {
            const bool choosePull = dg.allowPull && (pullFixedEff < dg.pushFixedTicks);
            polarity[e] = choosePull ? 3 : 0;
            for (std::size_t i = 0; i < m; ++i) {
                const auto v = dg.consumers[i];
                if (v < n)
                    unary[zBase + v] -= choosePull ? dg.pullPerColdTicks[i] : dg.pushPerColdTicks[i];
            }
            continue;
        }

        bool allPushGePull = true;
        bool allPullGePush = true;
        for (std::size_t i = 0; i < m; ++i) {
            const double d = dg.pushPerColdTicks[i] - dg.pullPerColdTicks[i];
            if (d < -1e-12)
                allPushGePull = false;
            if (d > 1e-12)
                allPullGePush = false;
        }

        const std::uint32_t se = delivBase + static_cast<std::uint32_t>(e);
        if (allPushGePull) {
            polarity[e] = 1; // s_e = 1 => Push
            unary[se] += (dg.pushFixedTicks - pullFixedEff);
            for (std::size_t i = 0; i < m; ++i) {
                const auto v = dg.consumers[i];
                if (v >= n)
                    continue;
                unary[zBase + v] -= dg.pullPerColdTicks[i];
                const double delta = std::max(0.0, dg.pushPerColdTicks[i] - dg.pullPerColdTicks[i]);
                if (const auto cap = toCap(delta); cap > 0)
                    finiteArcs.push_back({se, zBase + v, cap});
            }
        } else if (allPullGePush) {
            polarity[e] = 2; // s_e = 1 => Pull
            unary[se] += (pullFixedEff - dg.pushFixedTicks);
            for (std::size_t i = 0; i < m; ++i) {
                const auto v = dg.consumers[i];
                if (v >= n)
                    continue;
                unary[zBase + v] -= dg.pushPerColdTicks[i];
                const double delta = std::max(0.0, dg.pullPerColdTicks[i] - dg.pushPerColdTicks[i]);
                if (const auto cap = toCap(delta); cap > 0)
                    finiteArcs.push_back({se, zBase + v, cap});
            }
        } else {
            // Non-submodular crossing slopes: conservatively fix to cheaper all-cold mode.
            ++sol.nonSubmodularGroupsFixed;
            double pushTot = dg.pushFixedTicks;
            double pullTot = pullFixedEff;
            for (std::size_t i = 0; i < m; ++i) {
                pushTot += dg.pushPerColdTicks[i];
                pullTot += dg.pullPerColdTicks[i];
            }
            const bool pickPull = (pullTot < pushTot);
            polarity[e] = pickPull ? 3 : 0;
            for (std::size_t i = 0; i < m; ++i) {
                const auto v = dg.consumers[i];
                if (v < n)
                    unary[zBase + v] -= pickPull ? dg.pullPerColdTicks[i] : dg.pushPerColdTicks[i];
            }
        }
    }

    // Convert accumulated unary terms into finite S->u / u->T arcs and compute safe INF.
    std::int64_t sumFinite = 0;
    for (const auto& a : finiteArcs)
        sumFinite += a.cap;
    for (std::uint32_t u = 2; u < totalVerts; ++u) {
        const auto cap = toCap(unary[u]);
        if (cap == 0)
            continue;
        if (unary[u] > 0.0)
            finiteArcs.push_back({u, T, cap});
        else
            finiteArcs.push_back({S, u, cap});
        sumFinite += cap;
    }

    const std::int64_t infCap = std::min<std::int64_t>(
        std::numeric_limits<std::int64_t>::max() / 4,
        std::max<std::int64_t>(1000, sumFinite + 1000));

    DinicMinCut dinic(totalVerts);
    for (const auto& a : finiteArcs)
        dinic.addEdge(a.u, a.v, a.cap);
    for (const auto& a : infArcs)
        dinic.addEdge(a.u, a.v, infCap);

    (void)dinic.maxFlow(S, T);
    const auto inS = dinic.sourceSide(S);

    for (std::size_t v = 0; v < n; ++v) {
        const bool hv = inS[hBase + v] != 0;
        const bool zv = inS[zBase + v] != 0;
        if (zv) {
            sol.nodeModes[v] = cost::ExecutionMode::DirectFastPure;
            ++sol.directCount;
        } else if (hv) {
            sol.nodeModes[v] = cost::ExecutionMode::GuardedGroup;
            ++sol.guardedCount;
        } else {
            sol.nodeModes[v] = cost::ExecutionMode::EventDriven;
            ++sol.eventCount;
        }
    }

    for (std::size_t e = 0; e < nDeliv; ++e) {
        bool isPush = true;
        if (polarity[e] == 1)
            isPush = (inS[delivBase + e] != 0);
        else if (polarity[e] == 2)
            isPush = (inS[delivBase + e] == 0);
        else if (polarity[e] == 3)
            isPush = false;
        sol.deliveryModes[e] = isPush ? cost::DeliveryKind::Push : cost::DeliveryKind::PullGeneration;
        if (!isPush)
            ++sol.pullCount;
    }

    double baseExtra = 0.0;
    const std::vector<cost::ExecutionMode> allEv(n, cost::ExecutionMode::EventDriven);
    const std::vector<cost::DeliveryKind> allPush(nDeliv, cost::DeliveryKind::Push);
    sol.baselineEventTicks = evaluateHotEnergy(problem, allEv, allPush, 0.0, baseExtra);
    sol.totalEnergyTicks = evaluateHotEnergy(problem, sol.nodeModes, sol.deliveryModes, 0.0, sol.extraCodeBytes);
    sol.savedTicks = sol.baselineEventTicks - sol.totalEnergyTicks;
    return sol;
}

HotClassificationSolution solveHotClassificationWithBudget(const HotClassificationProblem& problem,
                                                           double maxExtraCodeBytes,
                                                           std::uint32_t maxIterations)
{
    auto sol0 = solveHotClassification(problem, 0.0);
    if (sol0.extraCodeBytes <= maxExtraCodeBytes || maxIterations == 0)
        return sol0;

    // Bracket an upper eta that satisfies the code-size budget.
    double lo = 0.0;
    double hi = 1e-3;
    auto bestFeasible = solveHotClassification(problem, hi);
    for (std::uint32_t k = 0; k < 24 && bestFeasible.extraCodeBytes > maxExtraCodeBytes; ++k) {
        lo = hi;
        hi *= 4.0;
        bestFeasible = solveHotClassification(problem, hi);
    }
    if (bestFeasible.extraCodeBytes > maxExtraCodeBytes)
        return bestFeasible;

    for (std::uint32_t iter = 0; iter < maxIterations; ++iter) {
        const double mid = 0.5 * (lo + hi);
        auto cand = solveHotClassification(problem, mid);
        if (cand.extraCodeBytes <= maxExtraCodeBytes) {
            if (cand.totalEnergyTicks < bestFeasible.totalEnergyTicks)
                bestFeasible = std::move(cand);
            hi = mid;
        } else {
            lo = mid;
        }
    }
    return bestFeasible;
}

std::vector<cost::ExecutionMode> HotClassificationMapping::expandNodeModes(
    const HotClassificationSolution& solution) const
{
    std::vector<cost::ExecutionMode> out(nodeToUnit.size(), cost::ExecutionMode::EventDriven);
    for (std::size_t v = 0; v < nodeToUnit.size(); ++v) {
        const auto u = nodeToUnit[v];
        if (u != kNoHotId && u < solution.nodeModes.size())
            out[v] = solution.nodeModes[u];
    }
    return out;
}

namespace {

struct ConditionalBranchReplay {
    double execProb = 1.0;        // rho_v = Pr(R_v = 1)
    double actProb = 1.0;         // p_v   = Pr(A_v = 1)
    double condMispredict = 0.0;  // mu_{v|R} replayed on {t : R_v(t) = 1}
};

// Bit-parallel chronological 2-bit saturating-counter BPU replay of actWords
// strictly over the executed-branch subsequence execWords (empty execWords => all cycles).
ConditionalBranchReplay replayActivityBranch(std::span<const std::uint64_t> actWords,
                                             std::span<const std::uint64_t> execWords,
                                             std::size_t samples,
                                             double fallbackActProb) noexcept
{
    ConditionalBranchReplay out;
    const double pFallback = std::clamp(fallbackActProb, 0.0, 1.0);
    if (samples == 0 || actWords.empty()) {
        const double denom = pFallback * pFallback + (1.0 - pFallback) * (1.0 - pFallback);
        out.execProb = 1.0;
        out.actProb = pFallback;
        out.condMispredict = denom > 1e-12 ? ((pFallback * (1.0 - pFallback)) / denom) : 0.0;
        return out;
    }

    const std::size_t words = (samples + 63u) / 64u;
    const std::size_t nW = std::min(words, actWords.size());
    const bool hasExec = !execWords.empty() && execWords.size() >= nW;
    const std::uint64_t lastMask = (samples % 64u == 0)
        ? ~std::uint64_t{0}
        : ((std::uint64_t{1} << (samples % 64u)) - 1u);

    std::uint8_t state = 1; // Canonical weakly not-taken reset.
    std::size_t execCnt = 0;
    std::size_t actCnt = 0;
    std::size_t missCnt = 0;

    for (std::size_t w = 0; w < nW; ++w) {
        const std::uint64_t validMask = (w + 1 == nW) ? lastMask : ~std::uint64_t{0};
        const std::uint64_t ex = (hasExec ? execWords[w] : ~std::uint64_t{0}) & validMask;
        if (ex == 0)
            continue;
        const std::uint64_t a = actWords[w] & ex;
        const unsigned cnt = static_cast<unsigned>(std::popcount(ex));
        const std::uint64_t packed = (ex == ~std::uint64_t{0}) ? a : packMaskedBits(a, ex);
        execCnt += cnt;
        actCnt += static_cast<std::size_t>(std::popcount(packed));

        std::uint64_t remBits = packed;
        unsigned rem = cnt;
        while (rem >= 8u) {
            const auto e = kSat2Lut[state][remBits & 0xFFu];
            state = e.nextState;
            missCnt += e.mispredicts;
            remBits >>= 8;
            rem -= 8u;
        }
        for (unsigned b = 0; b < rem; ++b) {
            const bool y = ((remBits >> b) & 1u) != 0;
            const bool pred = (state >= 2u);
            missCnt += static_cast<std::size_t>(pred != y);
            if (y) {
                if (state < 3u)
                    ++state;
            } else {
                if (state > 0u)
                    --state;
            }
        }
    }

    const double invS = 1.0 / static_cast<double>(samples);
    out.execProb = std::clamp(static_cast<double>(execCnt) * invS, 0.0, 1.0);
    out.actProb = std::clamp(static_cast<double>(actCnt) * invS, 0.0, 1.0);
    out.condMispredict = (execCnt > 0)
        ? std::clamp(static_cast<double>(missCnt) / static_cast<double>(execCnt), 0.0, 1.0)
        : 0.0;
    return out;
}

std::size_t collectNodeActivityWords(const Model& model, std::span<const core::OperationId> members,
                                     std::vector<std::uint64_t>& scratch,
                                     std::span<const std::uint64_t>& outView)
{
    return model.collectRisingActivityWords(members, scratch, outView);
}

} // namespace

std::size_t Model::collectRisingActivityWords(std::span<const core::OperationId> members,
                                              std::vector<std::uint64_t>& scratch,
                                              std::span<const std::uint64_t>& outView) const
{
    if (!data_ || members.empty()) {
        outView = {};
        return 0;
    }
    const std::size_t words = data_->needed.wordsPerRow;
    const std::size_t samples = data_->needed.samples;
    if (words == 0 || samples == 0) {
        outView = {};
        return 0;
    }

    const bool hasRisingMask = (data_->risingPhaseWords.size() >= words);
    const bool hasValidMask = (data_->validTransWords.size() >= words);
    bool anyRising = false;
    if (hasRisingMask) {
        if (!data_->workloads.empty()) {
            for (const auto& wl : data_->workloads) {
                if (wl.validRising > 0) {
                    anyRising = true;
                    break;
                }
            }
        } else {
            for (std::size_t w = 0; w < words; ++w) {
                if (data_->risingPhaseWords[w] != 0) {
                    anyRising = true;
                    break;
                }
            }
        }
    }

    // Fast path when no rising-phase clock mask exists (unit tests / predefined model):
    // preserve exact legacy foldedNeed union semantics.
    if (!anyRising) {
        if (members.size() == 1) {
            const auto bv = foldedNeed(members.front());
            outView = bv.words;
            return bv.samples;
        }
        std::size_t outSamples = 0;
        bool initialized = false;
        for (const auto op : members) {
            const auto bv = foldedNeed(op);
            if (bv.samples == 0 || bv.words.empty())
                continue;
            if (!initialized) {
                outSamples = bv.samples;
                scratch.assign(bv.words.begin(), bv.words.end());
                initialized = true;
            } else {
                const std::size_t nW = std::min(scratch.size(), bv.words.size());
                for (std::size_t w = 0; w < nW; ++w)
                    scratch[w] |= bv.words[w];
            }
        }
        if (!initialized) {
            outView = {};
            return 0;
        }
        outView = scratch;
        return outSamples;
    }

    // Rising-phase-aligned collection matching nodeWorkloadActivity() (P6A falling->rising carry
    // for pre-fold !opIsEventOp ops + dense packing of rising-edge cycles for Mode::Fast BPU replay).
    std::array<Word, 128> stackEv{};
    std::array<Word, 128> stackComb{};
    std::vector<Word> heapEv;
    std::vector<Word> heapComb;
    Word* evAcc = stackEv.data();
    Word* combAcc = stackComb.data();
    if (words > stackEv.size()) {
        heapEv.assign(words, 0);
        heapComb.assign(words, 0);
        evAcc = heapEv.data();
        combAcc = heapComb.data();
    } else {
        std::fill_n(evAcc, words, Word{0});
        std::fill_n(combAcc, words, Word{0});
    }

    const EventNeeds* curEventNeeds = eventNeeds_.get();
    bool anyKnown = false;
    for (const auto op : members) {
        const auto bv = foldedNeed(op);
        if (bv.words.empty())
            continue;
        anyKnown = true;
        const auto id = data_->operations.find(data_->graph, op);
        const bool fromEventNeeds = (curEventNeeds && id < curEventNeeds->rows.offsets.size() &&
                                     curEventNeeds->rows.offsets[id] != EventNeeds::unchanged);
        const bool isEv = fromEventNeeds || (id < data_->opIsEventOp.size() && data_->opIsEventOp[id] != 0);
        Word* dst = isEv ? evAcc : combAcc;
        const std::size_t nW = std::min(words, bv.words.size());
        for (std::size_t w = 0; w < nW; ++w)
            dst[w] |= bv.words[w];
    }
    if (!anyKnown) {
        outView = {};
        return 0;
    }

    scratch.assign(words + 1, 0ULL);
    std::size_t bitPos = 0;
    const auto appendRange = [&](std::size_t wBeg, std::size_t wEnd, bool useRising) {
        for (std::size_t wi = wBeg; wi < wEnd; ++wi) {
            const Word mask = useRising ? data_->risingPhaseWords[wi]
                            : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
            if (mask == 0)
                continue;
            Word combW = combAcc[wi];
            if (useRising && combW != 0) {
                const Word validW = hasValidMask ? data_->validTransWords[wi] : allActiveWord;
                combW &= validW;
                const Word missed = ~mask;
                combW = mask & (combW | (missed + (combW & missed)));
            }
            const Word actW = (evAcc[wi] | combW) & mask;
            const unsigned cnt = static_cast<unsigned>(std::popcount(mask));
            const std::uint64_t packed = (mask == ~Word{0}) ? actW : packMaskedBits(actW, mask);
            const std::size_t outW = bitPos >> 6;
            const unsigned shift = static_cast<unsigned>(bitPos & 63u);
            if (outW + 2 > scratch.size())
                scratch.resize(outW + 2, 0ULL);
            scratch[outW] |= (packed << shift);
            if (shift > 0 && shift + cnt > 64u)
                scratch[outW + 1] |= (packed >> (64u - shift));
            bitPos += cnt;
        }
    };

    if (!data_->workloads.empty()) {
        for (const auto& wl : data_->workloads) {
            const std::size_t wEnd = std::min(words, wl.wordBegin + wl.wordCount);
            appendRange(wl.wordBegin, wEnd, wl.validRising > 0);
        }
    } else {
        appendRange(0, words, true);
    }

    if (bitPos == 0) {
        outView = {};
        return 0;
    }
    scratch.resize((bitPos + 63u) / 64u);
    outView = scratch;
    return bitPos;
}

HotClassificationBuildResult buildHotClassificationProblem(const Model& model,
                                                           std::span<const ModelHotNodeDesc> nodes,
                                                           std::span<const ModelHotEdgeDesc> edges,
                                                           const HotPlanBuildOptions& options)
{
    HotClassificationBuildResult res;
    auto& prob = res.problem;
    auto& mapping = res.mapping;

    const std::size_t numNodes = nodes.size();
    const auto& priors = model.hwPriors();
    const auto& epoch = model.costEpoch();
    const double r = priors.coreToTscRatio;

    // Phase-4 sparse-safe DirectFastPure calibration overrides (defaults in HotPlanBuildOptions).
    const auto readEnvDouble = [](const char* name, double defVal, double lo, double hi) -> double {
        if (const char* s = std::getenv(name); s && *s) {
            char* end = nullptr;
            const double v = std::strtod(s, &end);
            if (end && end != s && std::isfinite(v))
                return std::clamp(v, lo, hi);
        }
        return std::clamp(defVal, lo, hi);
    };
    // Phase-6 P6A-m6b / Phase-7 P7A-m7c: Empirically calibrated rising-carry sparse-safe DirectFastPure floors:
    // - hierarchicalIsland == true (autonomous 1x8 CCD island): 0.55 floor (above XiangShan's 0.45-0.52
    //   half-rate cluster; kills the 2.6x partial-direct explosion while disabling PullGeneration).
    // - cacheGroups >= 4 (flat 64T 8x8): 0.48 (right below the 0.50 half-rate knee).
    // - cacheGroups >= 2 (flat 16T 2x8): 0.25 (eliminates cold <25% over-promotion).
    // - cacheGroups == 1 (8T 1x8): 0.0 (preserves 8T 14.821s golden path untouched).
    const double topoFloor = options.hierarchicalIsland ? 0.55
                           : (options.cacheGroups >= 4 ? 0.48
                              : (options.cacheGroups >= 2 ? 0.25 : 0.0));
    const double defaultMinDirect = std::max(options.minDirectActProb, topoFloor);
    const double minDirectProb = readEnvDouble("GRHSIM_HOT_MIN_DIRECT_PROB", defaultMinDirect, 0.0, 1.0);
    const double tageDamp = readEnvDouble("GRHSIM_HOT_TAGE_DAMP", options.tageBranchDamp, 0.0, 1.0);
    const double minPlainRemoteToggle = readEnvDouble(
        "GRHSIM_HOT_PLAIN_REMOTE_TOGGLE", options.minPlainStoreRemoteToggle, 0.0, 1.0);
    const double bPen = priors.branchMispredictTicks * tageDamp;
    const double tSlot = 1.0 * r;
    const double hSlot = 0.5 * r;

    mapping.nodeToUnit.assign(numNodes, kNoHotId);
    mapping.edgeToDeliveryGroup.assign(edges.size(), kNoHotId);
    mapping.edgePullRanges.assign(edges.size(), HotRange{0, 0});
    mapping.boundaryToSharedFeature.assign(edges.size(), kNoHotId);
    mapping.topologyFingerprint = options.topologyFingerprint;
    mapping.costModelFingerprint = epoch.graphFingerprint ^
        (static_cast<std::uint64_t>(epoch.semanticEpoch) << 32) ^
        static_cast<std::uint64_t>(epoch.placementEpoch);
    mapping.schemaVersion = options.schemaVersion;

    if (numNodes == 0)
        return res;

    // 1. Discover distinct physical TaskBytes (when supplied) and accumulate byte-level
    //    execution indicator R_B(t) = OR_{v in B} A_v(t) in one lean pass.
    std::unordered_map<HotId, std::uint32_t> byteDenseIdx;
    std::vector<HotId> denseToByteId;
    for (std::size_t i = 0; i < numNodes; ++i) {
        const auto bid = nodes[i].taskByteId;
        if (bid == kNoHotId)
            continue;
        auto [it, ins] = byteDenseIdx.try_emplace(bid, static_cast<std::uint32_t>(denseToByteId.size()));
        if (ins)
            denseToByteId.push_back(bid);
    }

    std::size_t traceSamples = 0;
    std::size_t traceWords = 0;
    std::vector<std::uint64_t> byteExecFlat;
    std::vector<std::uint64_t> scratch;
    std::vector<double> nodeBodyTicks(numNodes, 0.0);
    std::vector<double> nodeFallbackProb(numNodes, 1.0);
    std::vector<std::uint8_t> nodeAllowDirect(numNodes, 0);
    std::vector<std::uint8_t> nodeCanG4(numNodes, 0);

    for (std::size_t i = 0; i < numNodes; ++i) {
        const auto& nd = nodes[i];
        const auto dfStats = model.predictedNodeDurationStats(nd.staticCost, nd.members,
                                                              cost::ExecutionMode::DirectFastPure);
        const auto evStats = model.predictedNodeDurationStats(nd.staticCost, nd.members,
                                                              cost::ExecutionMode::EventDriven);
        nodeBodyTicks[i] = std::max(0.0, dfStats.meanTicks);
        nodeFallbackProb[i] = (nodeBodyTicks[i] > 1e-12)
            ? std::clamp(evStats.meanTicks / nodeBodyTicks[i], 0.0, 1.0)
            : 1.0;

        const bool hasExplicitFlags = (nd.semanticFlags != kHotFlagNone);
        const bool pureD1D5 = hasExplicitFlags
            ? ((nd.semanticFlags & kHotPureD1D5) != 0)
            : (nd.pureCombinational && !nd.hasExternalEffect);
        const bool domOnly = hasExplicitFlags
            ? ((nd.semanticFlags & kHotDominantOnlyGate) != 0)
            : nd.singleEventDomain;

        // Phase-4 Fix #1: Per-workload worst-case activity gate blocks Linux-only nodes
        // (e.g., p_CM=0.00, p_LX=0.85) from over-promoting to DirectFastPure on CoreMark!
        bool passesSparseGate = true;
        if (minDirectProb > 0.0 && model.sampleCount() > 0 && !nd.members.empty()) {
            const auto wlAct = model.nodeWorkloadActivity(nd.members);
            if (wlAct.workloadCount > 0 && wlAct.minWorkload < minDirectProb)
                passesSparseGate = false;
        }
        nodeAllowDirect[i] = (options.enableDirect && pureD1D5 && domOnly && passesSparseGate) ? 1 : 0;
        nodeCanG4[i] = (options.enableGuardedGroups && pureD1D5 && domOnly &&
                        nd.taskId != kNoHotId && nd.taskByteId != kNoHotId &&
                        nd.slotIndex != kNoHotId && nd.notifySignatureId != kNoHotId &&
                        (nd.semanticFlags & (kHotHasStickyOrFilter | kHotHasInternalReactiv)) == 0)
            ? 1 : 0;

        if (nd.taskByteId != kNoHotId) {
            std::span<const std::uint64_t> actView;
            const std::size_t s = collectNodeActivityWords(model, nd.members, scratch, actView);
            if (s > 0 && !actView.empty()) {
                if (traceSamples == 0) {
                    traceSamples = s;
                    traceWords = (s + 63u) / 64u;
                    byteExecFlat.assign(denseToByteId.size() * traceWords, 0ULL);
                }
                const auto bIdx = byteDenseIdx.at(nd.taskByteId);
                const std::size_t nW = std::min(traceWords, actView.size());
                std::uint64_t* dst = byteExecFlat.data() + static_cast<std::size_t>(bIdx) * traceWords;
                for (std::size_t w = 0; w < nW; ++w)
                    dst[w] |= actView[w];
            }
        }
    }

    // 2. Compute byte-gated conditional 2-bit BPU replay for every node.
    std::vector<double> nodeActProb(numNodes, 1.0);
    std::vector<double> nodeExecProb(numNodes, 1.0);
    std::vector<double> nodeCondMiss(numNodes, 0.0);
    for (std::size_t i = 0; i < numNodes; ++i) {
        std::span<const std::uint64_t> actView;
        const std::size_t s = collectNodeActivityWords(model, nodes[i].members, scratch, actView);
        std::span<const std::uint64_t> execView;
        if (nodes[i].taskByteId != kNoHotId && traceWords > 0 && s == traceSamples) {
            const auto bIdx = byteDenseIdx.at(nodes[i].taskByteId);
            execView = std::span<const std::uint64_t>(
                byteExecFlat.data() + static_cast<std::size_t>(bIdx) * traceWords, traceWords);
        }
        const auto rep = replayActivityBranch(actView, execView, s, nodeFallbackProb[i]);
        nodeActProb[i] = rep.actProb;
        nodeExecProb[i] = rep.execProb;
        nodeCondMiss[i] = rep.condMispredict;
    }

    // 3. Pre-Dinic Strict G4 Zero-Waste GuardedGroup Contraction.
    //    Group nodes sharing (taskId, taskByteId), sort by slotIndex, and greedily contract
    //    contiguous runs (2 <= k <= maxGuardedMembers) with identical structurally-interned
    //    notifySignatureId, identical helperRunId, D1-D5 purity, and positive branch saving.
    std::vector<std::uint8_t> contracted(numNodes, 0);
    std::map<std::pair<HotId, HotId>, std::vector<HotId>> byTaskByte;
    for (std::size_t i = 0; i < numNodes; ++i) {
        if (nodeCanG4[i])
            byTaskByte[{nodes[i].taskId, nodes[i].taskByteId}].push_back(static_cast<HotId>(i));
    }

    std::vector<std::vector<HotId>> contractedUnits;
    contractedUnits.reserve(numNodes);
    const std::uint32_t maxG = std::max<std::uint32_t>(2, options.maxGuardedMembers);
    for (auto& [key, list] : byTaskByte) {
        std::ranges::sort(list, [&](HotId a, HotId b) { return nodes[a].slotIndex < nodes[b].slotIndex; });
        std::size_t i = 0;
        while (i < list.size()) {
            std::size_t j = i + 1;
            while (j < list.size() && (j - i) < maxG) {
                const auto prev = list[j - 1];
                const auto cur = list[j];
                if (nodes[cur].slotIndex != nodes[prev].slotIndex + 1)
                    break;
                if (nodes[cur].notifySignatureId != nodes[prev].notifySignatureId)
                    break;
                if (nodes[cur].helperRunId != nodes[prev].helperRunId)
                    break;
                ++j;
            }
            const std::size_t k = j - i;
            if (k >= 2) {
                const auto leader = list[i];
                const double perSlotBr = nodeExecProb[leader] * (tSlot + nodeCondMiss[leader] * bPen) +
                                         nodeActProb[leader] * hSlot;
                if (static_cast<double>(k - 1) * perSlotBr > 0.0) {
                    std::vector<HotId> members(list.begin() + static_cast<std::ptrdiff_t>(i),
                                               list.begin() + static_cast<std::ptrdiff_t>(j));
                    for (const auto m : members)
                        contracted[m] = 1;
                    contractedUnits.push_back(std::move(members));
                }
            }
            i = j;
        }
    }

    // Emit all units in deterministic node-ID order (singletons + contracted G4 groups anchored at leader).
    std::unordered_map<HotId, std::size_t> leaderToGroupIdx;
    for (std::size_t g = 0; g < contractedUnits.size(); ++g)
        leaderToGroupIdx.emplace(contractedUnits[g].front(), g);

    prob.nodes.reserve(numNodes);
    for (std::size_t i = 0; i < numNodes; ++i) {
        if (contracted[i] && !leaderToGroupIdx.contains(static_cast<HotId>(i)))
            continue;
        const HotId unitId = static_cast<HotId>(prob.nodes.size());
        const HotId memberBegin = static_cast<HotId>(mapping.memberNodeIds.size());
        HotCandidateNode cand;
        cand.id = unitId;

        if (const auto it = leaderToGroupIdx.find(static_cast<HotId>(i)); it != leaderToGroupIdx.end()) {
            const auto& grp = contractedUnits[it->second];
            const std::size_t k = grp.size();
            const HotId leader = grp.front();
            double sumW = 0.0;
            bool allDirect = true;
            for (const auto m : grp) {
                mapping.nodeToUnit[m] = unitId;
                mapping.memberNodeIds.push_back(m);
                sumW += nodeBodyTicks[m];
                allDirect &= (nodeAllowDirect[m] != 0);
            }
            const double pG = nodeActProb[leader];
            const double rhoG = nodeExecProb[leader];
            const double muG = nodeCondMiss[leader];
            const double perSlotBr = rhoG * (tSlot + muG * bPen) + pG * hSlot;

            // Exact zero-waste G4 contraction (A_u(t) == A_v(t) => T_wasted = 0).
            cand.costEventDriven = pG * sumW + static_cast<double>(k) * perSlotBr;
            cand.costGuardedGroup = pG * sumW + perSlotBr;
            cand.costDirectFast = sumW;
            cand.codeBytesGuarded = -16.0 * static_cast<double>(k - 1);
            cand.codeBytesDirect = -16.0 * static_cast<double>(k);
            cand.allowGuarded = true;
            cand.allowDirect = allDirect;

            mapping.unitMembers.push_back({memberBegin, static_cast<HotId>(k)});
            mapping.unitLeader.push_back(leader);
            mapping.unitTaskId.push_back(nodes[leader].taskId);
            mapping.unitByteId.push_back(nodes[leader].taskByteId);
        } else {
            const auto v = static_cast<HotId>(i);
            const auto& nd = nodes[v];
            mapping.nodeToUnit[v] = unitId;
            mapping.memberNodeIds.push_back(v);

            const double pV = nodeActProb[v];
            const double rhoV = nodeExecProb[v];
            const double muV = nodeCondMiss[v];
            const double wV = nodeBodyTicks[v];
            const double brCost = rhoV * (tSlot + muV * bPen) + pV * hSlot;

            cand.costEventDriven = pV * wV + brCost;
            cand.costDirectFast = wV;
            cand.codeBytesDirect = -16.0;
            cand.allowDirect = (nodeAllowDirect[v] != 0);

            const bool legacyUngrouped = (nd.taskByteId == kNoHotId && nd.semanticFlags == kHotFlagNone);
            if (legacyUngrouped && options.enableGuardedGroups && nd.members.size() >= 2 && !nd.hasExternalEffect) {
                const auto gdStats = model.predictedNodeDurationStats(nd.staticCost, nd.members,
                                                                      cost::ExecutionMode::GuardedGroup);
                cand.costGuardedGroup = gdStats.meanTicks + 2.0;
                cand.codeBytesGuarded = 24.0;
                cand.allowGuarded = true;
            } else {
                cand.costGuardedGroup = cand.costEventDriven;
                cand.codeBytesGuarded = 0.0;
                cand.allowGuarded = false;
            }

            mapping.unitMembers.push_back({memberBegin, 1u});
            mapping.unitLeader.push_back(v);
            mapping.unitTaskId.push_back(nd.taskId);
            mapping.unitByteId.push_back(nd.taskByteId);
        }
        prob.nodes.push_back(cand);
    }

    // 4. All-Direct Physical Byte Shared Features (eliminates byte loadByte/if/clearByte).
    if (!denseToByteId.empty()) {
        std::vector<std::vector<HotId>> byteUnits(denseToByteId.size());
        std::vector<std::uint8_t> byteAllDirectOk(denseToByteId.size(), 1);
        for (HotId u = 0; u < static_cast<HotId>(prob.nodes.size()); ++u) {
            const auto bid = mapping.unitByteId[u];
            if (bid == kNoHotId)
                continue;
            const auto bIdx = byteDenseIdx.at(bid);
            byteUnits[bIdx].push_back(u);
            if (!prob.nodes[u].allowDirect)
                byteAllDirectOk[bIdx] = 0;
        }
        for (std::size_t bIdx = 0; bIdx < denseToByteId.size(); ++bIdx) {
            if (!byteAllDirectOk[bIdx] || byteUnits[bIdx].empty())
                continue;
            double rhoB = 1.0;
            double muB = 0.0;
            if (traceWords > 0) {
                const std::span<const std::uint64_t> bView(
                    byteExecFlat.data() + bIdx * traceWords, traceWords);
                const auto repB = replayActivityBranch(bView, {}, traceSamples, 0.5);
                rhoB = repB.actProb;
                muB = repB.condMispredict;
            }
            const double savingTicks = (0.75 * r) + rhoB * (1.5 * r) + muB * bPen;
            if (savingTicks > 0.0) {
                HotSharedFeature sf;
                sf.savingTicks = savingTicks;
                sf.requiredConsumers = std::move(byteUnits[bIdx]);
                sf.requireDirect = true;
                sf.codeByteSaving = 24.0;
                prob.sharedFeatures.push_back(std::move(sf));
            }
        }
    }

    // 5. Indivisible Shared-Helper Equality Locks (H11: prevents compute_shared_bytes_* fragmentation).
    if (options.preserveSharedHelpers) {
        std::map<HotId, std::vector<HotId>> helperUnits;
        std::map<HotId, std::vector<HotId>> helperNodes;
        for (std::size_t i = 0; i < numNodes; ++i) {
            const auto hid = nodes[i].helperRunId;
            if (hid == kNoHotId)
                continue;
            helperNodes[hid].push_back(static_cast<HotId>(i));
            helperUnits[hid].push_back(mapping.nodeToUnit[i]);
        }
        for (auto& [hid, units] : helperUnits) {
            const auto& hnodes = helperNodes[hid];
            const HotId hBegin = static_cast<HotId>(mapping.helperNodeIds.size());
            mapping.helperNodeIds.insert(mapping.helperNodeIds.end(), hnodes.begin(), hnodes.end());
            mapping.helperMembers.push_back({hBegin, static_cast<HotId>(hnodes.size())});

            std::ranges::sort(units);
            units.erase(std::unique(units.begin(), units.end()), units.end());
            if (units.size() < 2)
                continue;
            bool allAllowDirect = true;
            for (const auto u : units)
                allAllowDirect &= prob.nodes[u].allowDirect;
            if (!allAllowDirect) {
                for (const auto u : units)
                    prob.nodes[u].allowDirect = false;
            } else {
                for (std::size_t k = 0; k + 1 < units.size(); ++k) {
                    prob.implications.push_back({units[k], units[k + 1]});
                    prob.implications.push_back({units[k + 1], units[k]});
                }
            }
        }
    }

    // 6. Producer plainStore() Shared Features & Tiered Push vs PullLine Submodular Delivery Groups.
    prob.deliveryGroups.reserve(edges.size());
    for (std::size_t e = 0; e < edges.size(); ++e) {
        const auto& ed = edges[e];
        if (ed.consumerNodes.empty())
            continue;

        const double pProd = (ed.producerNode < numNodes) ? nodeActProb[ed.producerNode] : 1.0;
        const double chgProb = ed.boundaryValue ? model.toggleProb(ed.boundaryValue) : 0.5;

        // Deduplicated consumer units for plainStore() feature.
        std::vector<HotId> uniqUnits;
        uniqUnits.reserve(ed.consumerNodes.size());
        bool allConsumersAllowDirect = true;
        for (const auto cNode : ed.consumerNodes) {
            if (cNode >= numNodes)
                continue;
            const auto u = mapping.nodeToUnit[cNode];
            uniqUnits.push_back(u);
            allConsumersAllowDirect &= prob.nodes[u].allowDirect;
        }
        std::ranges::sort(uniqUnits);
        uniqUnits.erase(std::unique(uniqUnits.begin(), uniqUnits.end()), uniqUnits.end());
        if (uniqUnits.empty())
            continue;

        // Phase-4 Fix #3: Cross-CCD plainStore() silent-store RFO guard!
        // On cross-CCD boundaries with low toggleProb (< minPlainRemoteToggle), unconditional
        // grh_storage_[i] = next turns clean MESI-S lines into S->M RFOs on quiet cycles.
        bool hasRemoteCcd = (ed.remoteCcds > 0);
        if (!hasRemoteCcd && ed.producerCcdId != kNoHotId && ed.consumerCcdIds.size() == ed.consumerNodes.size()) {
            for (const auto cid : ed.consumerCcdIds) {
                if (cid != kNoHotId && cid != ed.producerCcdId) {
                    hasRemoteCcd = true;
                    break;
                }
            }
        }
        const bool plainSilentStoreSafe = !hasRemoteCcd || (chgProb >= minPlainRemoteToggle);
        const bool plainOk = ed.plainStoreEligible && plainSilentStoreSafe &&
                             ((ed.semanticFlags == kHotFlagNone) ||
                              ((ed.semanticFlags & kHotPlainStoreEligible) != 0));
        if (plainOk && allConsumersAllowDirect && pProd > 0.0) {
            HotSharedFeature feat;
            feat.savingTicks = pProd * (2.5 * r);
            feat.requiredConsumers = uniqUnits;
            feat.requireDirect = true;
            feat.codeByteSaving = 12.0;
            mapping.boundaryToSharedFeature[e] = static_cast<HotId>(prob.sharedFeatures.size());
            prob.sharedFeatures.push_back(std::move(feat));
        }

        const bool hasTieredMeta = (ed.consumerPushTiers.size() == ed.consumerNodes.size()) &&
                                   (ed.consumerFastReachable.size() == ed.consumerNodes.size());
        if (hasTieredMeta) {
            // Count routes per consumer CCD for PullLine remote S-line fetch amortization.
            std::unordered_map<HotId, std::uint32_t> ccdRouteCount;
            if (ed.consumerCcdIds.size() == ed.consumerNodes.size()) {
                for (const auto cid : ed.consumerCcdIds)
                    ++ccdRouteCount[cid];
            }

            std::map<HotId, std::pair<double, double>> pullUnitCosts; // unit -> {pushSum, pullSum}
            const HotId pullBegin = static_cast<HotId>(mapping.edgePullConsumerNodes.size());
            bool hasAtomicOrFallback = ed.fallbackTable;

            for (std::size_t i = 0; i < ed.consumerNodes.size(); ++i) {
                const auto cNode = ed.consumerNodes[i];
                if (cNode >= numNodes)
                    continue;
                const auto u = mapping.nodeToUnit[cNode];
                const auto tier = ed.consumerPushTiers[i];
                const bool remote = (tier == HotPushTier::CrossCcdPlane || tier == HotPushTier::CrossCcdAtomic);
                if (tier == HotPushTier::CrossCcdAtomic)
                    hasAtomicOrFallback = true;

                double pushTicks = 0.0;
                switch (tier) {
                case HotPushTier::SameTask:
                    pushTicks = chgProb * (0.5 * r);
                    break;
                case HotPushTier::IntraCcdOrdered:
                    pushTicks = chgProb * (3.5 * r) + (0.5 * r);
                    break;
                case HotPushTier::CrossCcdPlane:
                    pushTicks = chgProb * (priors.sameLineRemoteIncrementalTicks * 0.75) + (1.5 * r);
                    break;
                case HotPushTier::CrossCcdAtomic:
                    pushTicks = chgProb * (priors.uncontendedAtomicTicks + 5.0 * priors.contendedAtomicSlopeCrossCcd);
                    break;
                }
                if (ed.fallbackTable)
                    pushTicks += chgProb * (4.0 * r);

                double ccdAmort = 1.0;
                if (ed.consumerCcdIds.size() == ed.consumerNodes.size()) {
                    const auto itC = ccdRouteCount.find(ed.consumerCcdIds[i]);
                    if (itC != ccdRouteCount.end() && itC->second > 1)
                        ccdAmort = static_cast<double>(itC->second);
                }
                const double pullTicks = (remote ? 2.5 : 1.5) * r +
                                         (remote ? (0.12 * priors.syncCrossCcdTicks / ccdAmort) : 0.0);

                const bool eligible = options.enablePull &&
                                      !options.hierarchicalIsland &&
                                      options.cacheGroups > 1 &&
                                      ed.allowPull &&
                                      (ed.consumerFastReachable[i] != 0) &&
                                      (tier != HotPushTier::SameTask) &&
                                      (pushTicks >= pullTicks);
                if (eligible) {
                    auto& acc = pullUnitCosts[u];
                    acc.first += pushTicks;
                    acc.second += pullTicks;
                    mapping.edgePullConsumerNodes.push_back(cNode);
                } else {
                    // Fixed-Push consumer: contribute directly to non-Direct unary cost (1 - d_u) * pushTicks.
                    prob.nodes[u].costEventDriven += pushTicks;
                    prob.nodes[u].costGuardedGroup += pushTicks;
                }
            }

            const HotId pullCount = static_cast<HotId>(mapping.edgePullConsumerNodes.size()) - pullBegin;
            const std::size_t minPullConsumers = hasAtomicOrFallback ? 1u : 2u;
            if (pullUnitCosts.size() >= minPullConsumers) {
                HotDeliveryGroup dg;
                dg.id = static_cast<std::uint32_t>(e);
                dg.pushFixedTicks = 0.0;
                // Read-before-clear PullLine: local OR on change + amortized S->M clear upgrade.
                dg.pullFixedTicks = chgProb * (priors.localNonAtomicByteTicks + 2.0 * r +
                                               0.10 * priors.syncCrossCcdTicks);
                dg.allowPull = true;
                dg.codeBytesPull = 16.0;
                dg.consumers.reserve(pullUnitCosts.size());
                dg.pushPerColdTicks.reserve(pullUnitCosts.size());
                dg.pullPerColdTicks.reserve(pullUnitCosts.size());
                for (const auto& [u, costs] : pullUnitCosts) {
                    dg.consumers.push_back(u);
                    dg.pushPerColdTicks.push_back(costs.first);
                    dg.pullPerColdTicks.push_back(costs.second);
                }
                mapping.edgeToDeliveryGroup[e] = static_cast<HotId>(prob.deliveryGroups.size());
                mapping.edgePullRanges[e] = {pullBegin, pullCount};
                prob.deliveryGroups.push_back(std::move(dg));
            } else if (pullCount > 0) {
                // Too few eligible pull routes: fold back into fixed-Push cleanly.
                mapping.edgePullConsumerNodes.resize(pullBegin);
                for (const auto& [u, costs] : pullUnitCosts) {
                    prob.nodes[u].costEventDriven += costs.first;
                    prob.nodes[u].costGuardedGroup += costs.first;
                }
            }
        } else {
            // Legacy 3-arg caller path: keep exact submodular Push/Pull delivery pricing.
            const auto act = model.estimateActivationCost(chgProb,
                                                          static_cast<std::uint32_t>(ed.consumerNodes.size()),
                                                          ed.remoteCcds);
            const double perConsumerPush = act.expectedTicks / static_cast<double>(ed.consumerNodes.size());
            const double pullFixed = chgProb * (priors.localNonAtomicByteTicks + 2.0);
            const double perConsumerPull = (ed.remoteCcds > 0 ? 4.0 : 1.5) * r;

            const bool canPull = options.enablePull && ed.allowPull &&
                                 ed.consumerNodes.size() >= 4 &&
                                 (perConsumerPush >= perConsumerPull);
            HotDeliveryGroup dg;
            dg.id = static_cast<std::uint32_t>(e);
            dg.pushFixedTicks = 0.0;
            dg.pullFixedTicks = pullFixed;
            dg.consumers = uniqUnits;
            dg.pushPerColdTicks.assign(uniqUnits.size(), perConsumerPush);
            dg.pullPerColdTicks.assign(uniqUnits.size(), perConsumerPull);
            dg.allowPull = canPull;
            dg.codeBytesPull = canPull ? 16.0 : 0.0;
            if (canPull) {
                const HotId pullBegin = static_cast<HotId>(mapping.edgePullConsumerNodes.size());
                for (const auto cNode : ed.consumerNodes)
                    if (cNode < numNodes)
                        mapping.edgePullConsumerNodes.push_back(cNode);
                mapping.edgePullRanges[e] = {
                    pullBegin, static_cast<HotId>(mapping.edgePullConsumerNodes.size()) - pullBegin};
            }
            mapping.edgeToDeliveryGroup[e] = static_cast<HotId>(prob.deliveryGroups.size());
            prob.deliveryGroups.push_back(std::move(dg));
        }
    }

    return res;
}

HotClassificationProblem buildHotClassificationProblem(const Model& model,
                                                       std::span<const ModelHotNodeDesc> nodes,
                                                       std::span<const ModelHotEdgeDesc> edges)
{
    HotPlanBuildOptions opts;
    const auto& topo = model.targetTopology();
    opts.workerThreads = topo.simThreads;
    opts.cacheGroups = topo.ccdCount;
    opts.enablePull = true;
    return buildHotClassificationProblem(model, nodes, edges, opts).problem;
}

HotModeFeedback buildSeedHotFeedback(const Model& model,
                                     std::span<const ModelHotNodeDesc> nodes,
                                     std::span<const ModelHotEdgeDesc> edges,
                                     const HotPlanBuildOptions& options)
{
    HotModeFeedback fb;
    fb.abiVersion = 1;
    fb.iteration = 0;
    fb.workloadCount = static_cast<std::uint32_t>(std::min<std::size_t>(4, std::max<std::size_t>(1, model.workloadCount())));
    fb.workloadWeights = model.workloadWeights();
    fb.topologyFingerprint = options.topologyFingerprint;

    const std::size_t n = nodes.size();
    const auto& priors = model.hwPriors();
    const double r = priors.coreToTscRatio;
    const double bPen = priors.branchMispredictTicks * std::clamp(options.tageBranchDamp, 0.0, 1.0);
    const double tSlot = 1.0 * r;
    const double hSlot = 0.5 * r;

    const auto readEnvDoubleFb = [](const char* name, double defVal, double lo, double hi) -> double {
        if (const char* s = std::getenv(name); s && *s) {
            char* end = nullptr;
            const double v = std::strtod(s, &end);
            if (end && end != s && std::isfinite(v))
                return std::clamp(v, lo, hi);
        }
        return std::clamp(defVal, lo, hi);
    };
    const double topoFloorFb = options.hierarchicalIsland ? 0.55
                             : (options.cacheGroups >= 4 ? 0.48
                                : (options.cacheGroups >= 2 ? 0.25 : 0.0));
    const double defaultMinDirectFb = std::max(options.minDirectActProb, topoFloorFb);
    const double minDirectProbFb = readEnvDoubleFb("GRHSIM_HOT_MIN_DIRECT_PROB", defaultMinDirectFb, 0.0, 1.0);

    fb.nodes.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& nd = nodes[i];
        auto& out = fb.nodes[i];
        out.notifySignatureId = nd.notifySignatureId;
        out.staticBytes = static_cast<float>(std::max<std::uint64_t>(16, nd.staticCost * 4));

        const bool hasFlags = (nd.semanticFlags != kHotFlagNone);
        const bool pureD1D5 = hasFlags ? ((nd.semanticFlags & kHotPureD1D5) != 0)
                                       : (nd.pureCombinational && !nd.hasExternalEffect);
        const bool domOnly = hasFlags ? ((nd.semanticFlags & kHotDominantOnlyGate) != 0)
                                      : nd.singleEventDomain;
        const bool directLegal = options.enableDirect && pureD1D5 && domOnly;
        if (directLegal)
            out.flags |= kHotFbDirectLegal;
        if (pureD1D5 && domOnly && nd.notifySignatureId != kNoHotId &&
            (nd.semanticFlags & (kHotHasStickyOrFilter | kHotHasInternalReactiv)) == 0)
            out.flags |= kHotFbGuardEligible;

        const auto dfStats = model.predictedNodeDurationStats(nd.staticCost, nd.members,
                                                              cost::ExecutionMode::DirectFastPure);
        const double wV = std::max(0.0, dfStats.meanTicks);
        const auto wlAct = model.nodeWorkloadActivity(nd.members);
        const double pBlend = wlAct.blend;
        const double denom = pBlend * pBlend + (1.0 - pBlend) * (1.0 - pBlend);
        const double muIid = denom > 1e-12 ? ((pBlend * (1.0 - pBlend)) / denom) : 0.0;
        const double estEvent = pBlend * (wV + hSlot) + (tSlot + muIid * bPen);

        // Topology-neutral confident Direct prediction (respecting per-workload sparse gate).
        const bool predDirect = directLegal &&
                                (wlAct.minWorkload >= minDirectProbFb) &&
                                (wV < estEvent + 1.5 * r);
        if (predDirect) {
            out.execMode = cost::ExecutionMode::DirectFastPure;
            out.flags |= kHotFbHighConfidence;
            out.modeMeanTicks = wV;
            for (std::uint32_t k = 0; k < fb.workloadCount; ++k)
                out.workloadMeanTicks[k] = wV;
        } else {
            out.execMode = cost::ExecutionMode::EventDriven;
            double blendSum = 0.0;
            for (std::uint32_t k = 0; k < fb.workloadCount; ++k) {
                const double pk = (k < wlAct.workloadCount) ? wlAct.perWorkload[k] : pBlend;
                const double dk = pk * (wV + hSlot + tSlot) + (1.0 - pk) * kDeadNodeIdleTicks + 0.5 * muIid * bPen;
                out.workloadMeanTicks[k] = dk;
                blendSum += fb.workloadWeights[k] * dk;
            }
            if (fb.workloadCount < 4)
                out.workloadMeanTicks[fb.workloadCount] = blendSum;
            out.modeMeanTicks = blendSum;
        }
    }

    // Topology-neutral split Payload + PushActivation/PullLine probabilistic edge prior.
    const double G = static_cast<double>(std::max<std::uint32_t>(1, options.cacheGroups));
    fb.boundaries.resize(edges.size());
    fb.nets.reserve(edges.size() * 2);
    for (std::size_t e = 0; e < edges.size(); ++e) {
        const auto& ed = edges[e];
        if (ed.consumerNodes.empty())
            continue;
        const double qE = ed.boundaryValue ? model.toggleProb(ed.boundaryValue) : 0.5;
        const double payloadW = std::max(0.1, qE * priors.sameLineRemoteIncrementalTicks * 0.5);

        std::vector<HotId> allPins;
        std::vector<HotId> livePins;
        allPins.reserve(ed.consumerNodes.size() + 1);
        livePins.reserve(ed.consumerNodes.size() + 1);
        if (ed.producerNode < n) {
            allPins.push_back(ed.producerNode);
            livePins.push_back(ed.producerNode);
        }
        for (const auto c : ed.consumerNodes) {
            if (c >= n)
                continue;
            allPins.push_back(c);
            if (fb.nodes[c].execMode != cost::ExecutionMode::DirectFastPure)
                livePins.push_back(c);
        }

        // 1. Payload net (always retained).
        if (allPins.size() >= 2) {
            const HotId pBeg = static_cast<HotId>(fb.netPins.size());
            fb.netPins.insert(fb.netPins.end(), allPins.begin(), allPins.end());
            fb.nets.push_back({ed.producerNode, {pBeg, static_cast<HotId>(allPins.size())},
                               static_cast<HotId>(e), payloadW, HotNetKind::Payload});
        }

        const bool allDirect = (livePins.size() <= 1);
        auto& bf = fb.boundaries[e];
        bf.plainStore = allDirect ? 1 : 0;
        if (allDirect) {
            bf.deliveryKind = cost::DeliveryKind::Push;
            bf.modeCutWeight = payloadW;
            continue;
        }

        // Probabilistic expected remote CCD count for neutral Pull prior.
        const double fE = static_cast<double>(livePins.size() - 1);
        const double expRemote = (G > 1.0) ? ((G - 1.0) * (1.0 - std::pow(1.0 - 1.0 / G, fE))) : 0.0;
        const double pushActW = qE * priors.sameLineRemoteIncrementalTicks;
        const double pullActW = std::max(1.0, qE * 6.0 * r);
        const bool likelyPull = options.enablePull && (options.cacheGroups > 1) && ed.allowPull && (expRemote >= 3.0);
        const double actW = likelyPull ? (0.35 * pushActW + 0.65 * pullActW) : pushActW;

        bf.deliveryKind = likelyPull ? cost::DeliveryKind::PullGeneration : cost::DeliveryKind::Push;
        bf.modeCutWeight = payloadW + actW;
        const HotId aBeg = static_cast<HotId>(fb.netPins.size());
        fb.netPins.insert(fb.netPins.end(), livePins.begin(), livePins.end());
        fb.nets.push_back({ed.producerNode, {aBeg, static_cast<HotId>(livePins.size())},
                           static_cast<HotId>(e), actW,
                           likelyPull ? HotNetKind::PullLine : HotNetKind::PushActivation});
    }
    return fb;
}

HotModeFeedback buildModeFeedback(const Model& model,
                                  std::span<const ModelHotNodeDesc> nodes,
                                  std::span<const ModelHotEdgeDesc> edges,
                                  const HotClassificationMapping& mapping,
                                  const HotClassificationSolution& solution,
                                  const HotPlanBuildOptions& options,
                                  const HotModeFeedback* prev)
{
    HotModeFeedback fb;
    fb.abiVersion = 1;
    fb.iteration = prev ? (prev->iteration + 1u) : 1u;
    fb.workloadCount = static_cast<std::uint32_t>(std::min<std::size_t>(4, std::max<std::size_t>(1, model.workloadCount())));
    fb.workloadWeights = model.workloadWeights();
    fb.topologyFingerprint = options.topologyFingerprint;

    const std::size_t n = nodes.size();
    const auto& priors = model.hwPriors();
    const double r = priors.coreToTscRatio;
    const double bPen = priors.branchMispredictTicks * std::clamp(options.tageBranchDamp, 0.0, 1.0);
    const double tSlot = 1.0 * r;
    const double hSlot = 0.5 * r;
    const double alpha = std::clamp(options.feedbackDampingAlpha, 0.0, 1.0);

    const auto expanded = mapping.expandNodeModes(solution);
    fb.nodes.resize(n);

    // 1. Exact mode-conditioned per-workload linear means for every schedule node.
    for (std::size_t i = 0; i < n; ++i) {
        const auto& nd = nodes[i];
        auto& out = fb.nodes[i];
        out.execMode = (i < expanded.size()) ? expanded[i] : cost::ExecutionMode::EventDriven;
        out.notifySignatureId = nd.notifySignatureId;
        out.staticBytes = static_cast<float>(std::max<std::uint64_t>(16, nd.staticCost * 4));

        const HotId unit = (i < mapping.nodeToUnit.size()) ? mapping.nodeToUnit[i] : kNoHotId;
        const bool isLeader = (unit != kNoHotId && unit < mapping.unitLeader.size() && mapping.unitLeader[unit] == i);
        if (out.execMode == cost::ExecutionMode::GuardedGroup && unit != kNoHotId) {
            out.guardGroupId = unit;
            if (isLeader)
                out.flags |= kHotFbGuardLeader;
            out.flags |= kHotFbGuardEligible;
        }
        if (out.execMode == cost::ExecutionMode::DirectFastPure)
            out.flags |= (kHotFbDirectLegal | kHotFbHighConfidence);

        const auto dfStats = model.predictedNodeDurationStats(nd.staticCost, nd.members,
                                                              cost::ExecutionMode::DirectFastPure);
        const double wV = std::max(0.0, dfStats.meanTicks);
        if (out.execMode == cost::ExecutionMode::DirectFastPure) {
            out.modeMeanTicks = wV;
            for (std::uint32_t k = 0; k < fb.workloadCount; ++k)
                out.workloadMeanTicks[k] = wV;
            if (fb.workloadCount < 4)
                out.workloadMeanTicks[fb.workloadCount] = wV;
        } else {
            const auto wlAct = model.nodeWorkloadActivity(nd.members);
            const double pBlend = wlAct.blend;
            const double denom = pBlend * pBlend + (1.0 - pBlend) * (1.0 - pBlend);
            const double mu = denom > 1e-12 ? ((pBlend * (1.0 - pBlend)) / denom) : 0.0;
            const bool chargeBranch = (out.execMode == cost::ExecutionMode::EventDriven) || isLeader;
            double blendSum = 0.0;
            for (std::uint32_t k = 0; k < fb.workloadCount; ++k) {
                const double pk = (k < wlAct.workloadCount) ? wlAct.perWorkload[k] : pBlend;
                const double dk = pk * (wV + (chargeBranch ? (hSlot + tSlot) : 0.0)) +
                                  (1.0 - pk) * (chargeBranch ? kDeadNodeIdleTicks : 0.0) +
                                  (chargeBranch ? (mu * bPen) : 0.0);
                out.workloadMeanTicks[k] = dk;
                blendSum += fb.workloadWeights[k] * dk;
            }
            if (fb.workloadCount < 4)
                out.workloadMeanTicks[fb.workloadCount] = blendSum;
            out.modeMeanTicks = blendSum;
        }
    }

    // 2. Physical Split-Net Feedback: Payload (always) + PushActivation (non-Direct, non-Pulled) +
    //    Physical PullLine (aggregated ONCE per producerTask / physical 64B PullLine!).
    struct PullLineAgg {
        HotId producerNode = kNoHotId;
        HotId lineId = kNoHotId;
        double maxReadProb = 0.0;
        std::vector<HotId> consumers;
    };
    std::map<HotId, PullLineAgg> pullLinesByProdTask;

    fb.boundaries.resize(edges.size());
    fb.nets.reserve(edges.size() * 2);
    for (std::size_t e = 0; e < edges.size(); ++e) {
        const auto& ed = edges[e];
        if (ed.consumerNodes.empty())
            continue;
        const double qE = ed.boundaryValue ? model.toggleProb(ed.boundaryValue) : 0.5;
        const double payloadW = std::max(0.1, qE * priors.sameLineRemoteIncrementalTicks * 0.5);

        std::vector<HotId> allPins;
        std::vector<HotId> livePushPins;
        allPins.reserve(ed.consumerNodes.size() + 1);
        livePushPins.reserve(ed.consumerNodes.size() + 1);
        if (ed.producerNode < n) {
            allPins.push_back(ed.producerNode);
            livePushPins.push_back(ed.producerNode);
        }

        const HotId dgIdx = (e < mapping.edgeToDeliveryGroup.size()) ? mapping.edgeToDeliveryGroup[e] : kNoHotId;
        const bool isPull = (dgIdx != kNoHotId && dgIdx < solution.deliveryModes.size() &&
                             solution.deliveryModes[dgIdx] == cost::DeliveryKind::PullGeneration);

        std::unordered_set<HotId> pulledConsumers;
        if (isPull && e < mapping.edgePullRanges.size()) {
            const auto rng = mapping.edgePullRanges[e];
            for (HotId k = 0; k < rng.count; ++k) {
                const auto c = mapping.edgePullConsumerNodes[rng.begin + k];
                if (c < n && fb.nodes[c].execMode != cost::ExecutionMode::DirectFastPure)
                    pulledConsumers.insert(c);
            }
        }

        bool anyNonDirect = false;
        for (const auto c : ed.consumerNodes) {
            if (c >= n)
                continue;
            allPins.push_back(c);
            if (fb.nodes[c].execMode != cost::ExecutionMode::DirectFastPure) {
                anyNonDirect = true;
                if (!pulledConsumers.contains(c))
                    livePushPins.push_back(c);
            }
        }

        // Always emit Payload net.
        if (allPins.size() >= 2) {
            const HotId pBeg = static_cast<HotId>(fb.netPins.size());
            fb.netPins.insert(fb.netPins.end(), allPins.begin(), allPins.end());
            fb.nets.push_back({ed.producerNode, {pBeg, static_cast<HotId>(allPins.size())},
                               static_cast<HotId>(e), payloadW, HotNetKind::Payload});
        }

        auto& bf = fb.boundaries[e];
        bf.plainStore = anyNonDirect ? 0 : 1;
        bf.deliveryKind = (isPull && !pulledConsumers.empty()) ? cost::DeliveryKind::PullGeneration
                                                               : cost::DeliveryKind::Push;

        double rawActW = 0.0;
        if (livePushPins.size() >= 2) {
            rawActW = qE * priors.sameLineRemoteIncrementalTicks;
            const double prevW = (prev && e < prev->boundaries.size()) ? prev->boundaries[e].modeCutWeight : (payloadW + rawActW);
            const double dampedPushW = std::max(0.1, (1.0 - alpha) * std::max(0.0, prevW - payloadW) + alpha * rawActW);
            const HotId aBeg = static_cast<HotId>(fb.netPins.size());
            fb.netPins.insert(fb.netPins.end(), livePushPins.begin(), livePushPins.end());
            fb.nets.push_back({ed.producerNode, {aBeg, static_cast<HotId>(livePushPins.size())},
                               static_cast<HotId>(e), dampedPushW, HotNetKind::PushActivation});
            rawActW = dampedPushW;
        }

        if (isPull && !pulledConsumers.empty()) {
            const HotId prodKey = (ed.producerTaskId != kNoHotId) ? ed.producerTaskId : ed.producerNode;
            auto [it, ins] = pullLinesByProdTask.try_emplace(prodKey);
            if (ins) {
                it->second.producerNode = ed.producerNode;
                it->second.lineId = static_cast<HotId>(pullLinesByProdTask.size() - 1u);
            }
            it->second.maxReadProb = std::max(it->second.maxReadProb, qE);
            for (const auto c : pulledConsumers)
                it->second.consumers.push_back(c);
            bf.physicalPullLineId = it->second.lineId;
            rawActW += std::max(0.5, qE * 4.0 * r);
        }

        const double targetCut = payloadW + rawActW;
        if (prev && e < prev->boundaries.size())
            bf.modeCutWeight = (1.0 - alpha) * prev->boundaries[e].modeCutWeight + alpha * targetCut;
        else
            bf.modeCutWeight = targetCut;
    }

    // Emit ONE physical PullLine hyperedge per producer-owned 64B PullLine!
    for (auto& [prodKey, agg] : pullLinesByProdTask) {
        std::ranges::sort(agg.consumers);
        agg.consumers.erase(std::unique(agg.consumers.begin(), agg.consumers.end()), agg.consumers.end());
        if (agg.consumers.empty())
            continue;
        const HotId lBeg = static_cast<HotId>(fb.netPins.size());
        if (agg.producerNode < n)
            fb.netPins.push_back(agg.producerNode);
        fb.netPins.insert(fb.netPins.end(), agg.consumers.begin(), agg.consumers.end());
        const HotId pinCnt = static_cast<HotId>(fb.netPins.size()) - lBeg;
        if (pinCnt >= 2) {
            const double lineCost = std::max(1.0, agg.maxReadProb * 8.0 * r);
            fb.nets.push_back({agg.producerNode, {lBeg, pinCnt}, agg.lineId, lineCost, HotNetKind::PullLine});
        }
    }

    return fb;
}

bool solveCcdRepCutClosure(const CcdRepCutProblem& problem, CcdRepCutSolution& solution)
{
    if (problem.vertexCount < 2 || problem.source >= problem.vertexCount ||
        problem.sink >= problem.vertexCount || problem.source == problem.sink ||
        solution.sourceSide == nullptr)
        return false;
    if (problem.arcCount > 0 && problem.arcs == nullptr)
        return false;

    DinicMinCut dinic(problem.vertexCount);
    constexpr std::uint64_t kMaxCap = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / 4);
    for (std::uint32_t i = 0; i < problem.arcCount; ++i) {
        const auto& a = problem.arcs[i];
        if (a.from >= problem.vertexCount || a.to >= problem.vertexCount)
            return false;
        if (a.capacity == 0 || a.from == a.to)
            continue;
        const auto cap = static_cast<std::int64_t>(std::min(a.capacity, kMaxCap));
        dinic.addEdge(a.from, a.to, cap);
    }

    const std::int64_t flow = dinic.maxFlow(problem.source, problem.sink);
    const auto reach = dinic.sourceSide(problem.source);
    solution.cutCost = static_cast<std::uint64_t>(std::max<std::int64_t>(0, flow));
    for (std::uint32_t v = 0; v < problem.vertexCount; ++v)
        solution.sourceSide[v] = reach[v] ? 1u : 0u;
    return true;
}

std::array<double, 4> Model::opWorkloadLiveTicks(core::OperationId operation) const noexcept
{
    std::array<double, 4> out{};
    if (!data_ || !operation) {
        out.fill(1.0);
        return out;
    }
    const double bodyTicks = calibratedBodyTicks(operation);
    const std::array<core::OperationId, 1> single{operation};
    const auto wa = nodeWorkloadActivity(single);
    const auto wts = workloadWeights();
    const std::size_t nWl = std::min<std::size_t>(3, std::max<std::size_t>(1, static_cast<std::size_t>(wa.workloadCount)));
    double blend = 0.0;
    for (std::size_t k = 0; k < nWl; ++k) {
        const double pk = std::clamp(wa.perWorkload[k], 0.0, 1.0);
        // Phase-7 P7A-m7b: Individual dead ops inside skipped supernodes cost 0.0 ticks
        // (charging kDeadNodeIdleTicks=0.125 per op across 2.9M dead ops inflated chip total by +362k!).
        const double tk = (pk > 1e-6) ? (pk * bodyTicks) : 0.0;
        out[k] = tk;
        blend += wts[k] * tk;
    }
    out[3] = blend;
    for (std::size_t k = nWl; k < 3; ++k)
        out[k] = blend;
    return out;
}

double Model::opLiveTicks(core::OperationId operation) const noexcept
{
    return opWorkloadLiveTicks(operation)[3];
}

double Model::stateToggleRatePerCycle(core::OperationId stateDecl) const noexcept
{
    if (!data_ || !stateDecl)
        return 1.0;
    const double rawRate = std::clamp(stateChangeProb(stateDecl), 0.0, 1.0);
    if (data_->source != ModelSource::BoolDiff || data_->workloads.empty())
        return rawRate;

    // stateChangeBlend divides by validPhases (half-cycles = rising + falling).
    // Normalize to per-clock-cycle toggle rate when rising phases are present (typically 2.0x).
    double wSum = 0.0;
    double scaleSum = 0.0;
    for (const auto& wl : data_->workloads) {
        if (wl.validRising > 0 && wl.validPhases > 0) {
            const double ratio = static_cast<double>(wl.validPhases) / static_cast<double>(wl.validRising);
            scaleSum += wl.weight * std::clamp(ratio, 1.0, 4.0);
            wSum += wl.weight;
        }
    }
    const double phasesPerCycle = (wSum > 0.0) ? (scaleSum / wSum) : 1.0;
    return std::clamp(rawRate * phasesPerCycle, 0.0, 1.0);
}

double RepCutScenarioTable::estimatedLiveCost(std::size_t unit) const noexcept
{
    if (unit >= numOps)
        return 0.0;
    double total = static_cast<double>(opLiveBlend[unit]);
    if (termOffsets.size() > unit + 1) {
        const std::uint32_t beg = termOffsets[unit];
        const std::uint32_t end = termOffsets[unit + 1];
        for (std::uint32_t ti = beg; ti < end && ti < auxiliaryTerms.size(); ++ti) {
            const std::uint32_t ai = auxiliaryTerms[ti].auxIndex;
            if (static_cast<std::size_t>(ai) * 4 + 3 < auxiliaryWorkloadTicks.size())
                total += static_cast<double>(auxiliaryWorkloadTicks[static_cast<std::size_t>(ai) * 4 + 3]);
        }
    }
    return total;
}

void RepCutScenarioTable::updateIsland(std::size_t opIdx, std::size_t island, bool add,
                                       std::span<double> islandScenarioTicks,
                                       std::span<double> islandWorkloadTicks) const noexcept
{
    if (opIdx >= numOps)
        return;
    const double sign = add ? 1.0 : -1.0;
    const bool hasWl = islandWorkloadTicks.size() >= (island + 1) * 4;
    const bool hasSc = numScenarios > 0 && islandScenarioTicks.size() >= (island + 1) * numScenarios;
    if (hasWl) {
        double* wDst = islandWorkloadTicks.data() + island * 4;
        const float* wSrc = opWorkloadTicks.data() + opIdx * 4;
        wDst[0] += sign * static_cast<double>(wSrc[0]);
        wDst[1] += sign * static_cast<double>(wSrc[1]);
        wDst[2] += sign * static_cast<double>(wSrc[2]);
        wDst[3] += sign * static_cast<double>(wSrc[3]);
    }
    if (hasSc) {
        const double act = sign * static_cast<double>(opActiveTicks[opIdx]);
        if (act != 0.0) {
            double* sDst = islandScenarioTicks.data() + island * numScenarios;
            const std::uint64_t lo = opScenarioBits[opIdx * 2];
            const std::uint64_t hi = opScenarioBits[opIdx * 2 + 1];
            for (std::uint64_t m = lo; m; m &= (m - 1)) {
                const unsigned k = static_cast<unsigned>(std::countr_zero(m));
                if (k < numScenarios)
                    sDst[k] += act;
            }
            for (std::uint64_t m = hi; m; m &= (m - 1)) {
                const unsigned k = 64u + static_cast<unsigned>(std::countr_zero(m));
                if (k < numScenarios)
                    sDst[k] += act;
            }
        }
    }
    if (termOffsets.size() > opIdx + 1) {
        const std::uint32_t beg = termOffsets[opIdx];
        const std::uint32_t end = termOffsets[opIdx + 1];
        for (std::uint32_t ti = beg; ti < end && ti < auxiliaryTerms.size(); ++ti) {
            const auto& term = auxiliaryTerms[ti];
            const std::size_t ai = term.auxIndex;
            if (hasWl && ai * 4 + 3 < auxiliaryWorkloadTicks.size()) {
                double* wDst = islandWorkloadTicks.data() + island * 4;
                const float* wSrc = auxiliaryWorkloadTicks.data() + ai * 4;
                wDst[0] += sign * static_cast<double>(wSrc[0]);
                wDst[1] += sign * static_cast<double>(wSrc[1]);
                wDst[2] += sign * static_cast<double>(wSrc[2]);
                wDst[3] += sign * static_cast<double>(wSrc[3]);
            }
            if (hasSc && ai * 2 + 1 < auxiliaryScenarioBits.size()) {
                const double act = sign * static_cast<double>(term.ticks);
                if (act != 0.0) {
                    double* sDst = islandScenarioTicks.data() + island * numScenarios;
                    const std::uint64_t lo = auxiliaryScenarioBits[ai * 2];
                    const std::uint64_t hi = auxiliaryScenarioBits[ai * 2 + 1];
                    for (std::uint64_t m = lo; m; m &= (m - 1)) {
                        const unsigned k = static_cast<unsigned>(std::countr_zero(m));
                        if (k < numScenarios)
                            sDst[k] += act;
                    }
                    for (std::uint64_t m = hi; m; m &= (m - 1)) {
                        const unsigned k = 64u + static_cast<unsigned>(std::countr_zero(m));
                        if (k < numScenarios)
                            sDst[k] += act;
                    }
                }
            }
        }
    }
}

RepCutScenarioTable::Metrics RepCutScenarioTable::evaluateIslands(
    std::size_t numIslands,
    std::span<const double> islandScenarioTicks,
    std::span<const double> islandWorkloadTicks) const noexcept
{
    Metrics m;
    if (numIslands == 0)
        return m;

    // 1. Per-workload max/mean ratios across all islands.
    if (islandWorkloadTicks.size() >= numIslands * 4) {
        for (std::size_t w = 0; w < 4; ++w) {
            double sum = 0.0;
            double mx = 0.0;
            for (std::size_t c = 0; c < numIslands; ++c) {
                const double v = std::max(0.0, islandWorkloadTicks[c * 4 + w]);
                sum += v;
                if (v > mx)
                    mx = v;
            }
            const double mean = sum / static_cast<double>(numIslands);
            m.workloadMaxTicks[w] = mx;
            m.workloadMaxOverMean[w] = (mean > 1e-9) ? (mx / mean) : 1.0;
        }
    }

    // 2. Exact correlated scenario makespan E[max_c T_c(t)] and straggler amplification.
    if (numScenarios > 0 && islandScenarioTicks.size() >= numIslands * numScenarios) {
        std::vector<double> meanIsland(numIslands, 0.0);
        double makespan = 0.0;
        for (std::size_t k = 0; k < numScenarios; ++k) {
            const double wk = (k < scenarioWeight.size()) ? scenarioWeight[k] : (1.0 / static_cast<double>(numScenarios));
            double maxK = 0.0;
            for (std::size_t c = 0; c < numIslands; ++c) {
                const double tc = std::max(0.0, islandScenarioTicks[c * numScenarios + k]);
                meanIsland[c] += wk * tc;
                if (tc > maxK)
                    maxK = tc;
            }
            makespan += wk * maxK;
        }
        double maxMean = 0.0;
        for (double v : meanIsland)
            maxMean = std::max(maxMean, v);
        m.expectedMakespan = makespan;
        m.maxMeanIsland = maxMean;
        m.stragglerAmplification = (maxMean > 1e-9) ? (makespan / maxMean) : 1.0;
    } else {
        m.maxMeanIsland = m.workloadMaxTicks[3];
        m.expectedMakespan = m.workloadMaxTicks[3];
        m.stragglerAmplification = 1.0;
    }
    return m;
}

RepCutScenarioTable Model::buildRepCutScenarioTable(std::span<const core::OperationId> ops,
                                                    std::size_t maxScenarios) const
{
    RepCutScenarioTable tbl;
    tbl.numOps = ops.size();
    tbl.opLiveBlend.assign(ops.size(), 0.0f);
    tbl.opWorkloadTicks.assign(ops.size() * 4, 0.0f);
    tbl.opActiveTicks.assign(ops.size(), 0.0f);
    tbl.opScenarioBits.assign(ops.size() * RepCutScenarioTable::kWords, 0ULL);

    if (!data_ || ops.empty())
        return tbl;

    tbl.numWorkloads = std::min<std::size_t>(3, std::max<std::size_t>(1, workloadCount()));
    tbl.workloadWeights = workloadWeights();

    // Select up to min(maxScenarios, 128) rising-edge scenario slots, reusing portableSlots when ready.
    const std::size_t words = data_->needed.wordsPerRow;
    const bool hasRisingMask = (data_->risingPhaseWords.size() >= words && words > 0);
    const bool hasValidMask = (data_->validTransWords.size() >= words && words > 0);

    std::vector<PortableScenarioSlot> slots;
    const std::size_t capK = std::min<std::size_t>(maxScenarios, RepCutScenarioTable::kMaxScenarios);
    if (data_->hasPortableScenarios && !data_->portableSlots.empty()) {
        const std::size_t nS = std::min(capK, data_->portableSlots.size());
        slots.assign(data_->portableSlots.begin(), data_->portableSlots.begin() + static_cast<std::ptrdiff_t>(nS));
    } else if (capK > 0 && words > 0) {
        // Fallback: uniformly sample rising-edge (or valid) slots per workload directly from masks.
        const std::size_t nWl = data_->workloads.empty() ? 1u : data_->workloads.size();
        for (std::size_t wlIdx = 0; wlIdx < nWl && slots.size() < capK; ++wlIdx) {
            const std::size_t wBeg = data_->workloads.empty() ? 0u : data_->workloads[wlIdx].wordBegin;
            const std::size_t wEnd = data_->workloads.empty()
                ? words
                : std::min(words, data_->workloads[wlIdx].wordBegin + data_->workloads[wlIdx].wordCount);
            const bool useRising = hasRisingMask && (data_->workloads.empty() || data_->workloads[wlIdx].validRising > 0);
            std::vector<PortableScenarioSlot> cand;
            for (std::size_t wi = wBeg; wi < wEnd; ++wi) {
                Word m = useRising ? data_->risingPhaseWords[wi]
                       : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                for (; m; m &= (m - 1)) {
                    cand.push_back({static_cast<std::uint32_t>(wi),
                                    static_cast<std::uint8_t>(std::countr_zero(m)),
                                    static_cast<std::uint16_t>(wlIdx)});
                }
            }
            if (cand.empty())
                continue;
            const std::size_t quota = std::max<std::size_t>(1, (capK + nWl - 1) / nWl);
            const std::size_t take = std::min({quota, cand.size(), capK - slots.size()});
            for (std::size_t j = 0; j < take; ++j) {
                const std::size_t pick = (j * cand.size()) / take;
                slots.push_back(cand[pick]);
            }
        }
    }

    const std::size_t K = slots.size();
    tbl.numScenarios = K;
    tbl.scenarioWorkload.resize(K, 0);
    tbl.scenarioWeight.resize(K, 0.0);
    if (K > 0) {
        std::array<std::size_t, 4> cntPerWl{};
        for (std::size_t k = 0; k < K; ++k) {
            const std::size_t w = std::min<std::size_t>(3, slots[k].workloadIdx);
            tbl.scenarioWorkload[k] = static_cast<std::uint8_t>(w);
            ++cntPerWl[w];
        }
        double totalW = 0.0;
        for (std::size_t k = 0; k < K; ++k) {
            const std::size_t w = tbl.scenarioWorkload[k];
            const double ww = (w < tbl.numWorkloads) ? tbl.workloadWeights[w] : (1.0 / static_cast<double>(tbl.numWorkloads));
            tbl.scenarioWeight[k] = (cntPerWl[w] > 0) ? (ww / static_cast<double>(cntPerWl[w])) : 0.0;
            totalW += tbl.scenarioWeight[k];
        }
        if (totalW > 0.0) {
            for (double& sw : tbl.scenarioWeight)
                sw /= totalW;
        }
    }

    const bool useCachedPortable = data_->hasPortableScenarios && !data_->portableDirty &&
                                   !data_->portableOpRow.empty() && !data_->portableOpBits.empty() &&
                                   data_->portableWordsPerOp >= 1 &&
                                   K <= data_->portableSlots.size();
    const EventNeeds* curEventNeeds = eventNeeds_.get();
    const std::size_t nWl = data_->workloads.empty() ? 1u : std::min<std::size_t>(3, data_->workloads.size());

    // Precompute per-workload denominators once for fast single-pass per-op fill.
    std::array<std::size_t, 4> wlDenom{};
    std::array<bool, 4> wlUseRising{};
    for (std::size_t w = 0; w < nWl; ++w) {
        if (!data_->workloads.empty()) {
            const auto& wl = data_->workloads[w];
            const std::size_t wEnd = std::min(words, wl.wordBegin + wl.wordCount);
            wlUseRising[w] = hasRisingMask && (wl.validRising > 0);
            std::size_t d = 0;
            for (std::size_t wi = wl.wordBegin; wi < wEnd; ++wi) {
                const Word mask = wlUseRising[w] ? data_->risingPhaseWords[wi]
                                : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                d += static_cast<std::size_t>(std::popcount(mask));
            }
            wlDenom[w] = (d > 0) ? d : std::max<std::size_t>(1, wl.validTransitions);
        } else {
            wlUseRising[w] = false;
            wlDenom[w] = std::max<std::size_t>(1, data_->needed.samples);
        }
    }

    for (std::size_t i = 0; i < ops.size(); ++i) {
        const auto op = ops[i];
        const auto id = data_->operations.find(data_->graph, op);
        const double bodyTicks = calibratedBodyTicks(op);
        tbl.opActiveTicks[i] = static_cast<float>(bodyTicks);

        const auto bv = foldedNeed(op);
        if (bv.words.empty() || words == 0) {
            for (std::size_t w = 0; w < 4; ++w)
                tbl.opWorkloadTicks[i * 4 + w] = static_cast<float>(bodyTicks);
            tbl.opLiveBlend[i] = static_cast<float>(bodyTicks);
            if (K > 0) {
                tbl.opScenarioBits[i * 2] = (K >= 64) ? ~0ULL : ((1ULL << K) - 1ULL);
                tbl.opScenarioBits[i * 2 + 1] = (K > 64) ? ((K >= 128) ? ~0ULL : ((1ULL << (K - 64)) - 1ULL)) : 0ULL;
            }
            continue;
        }

        const bool fromEventNeeds = (curEventNeeds && id < curEventNeeds->rows.offsets.size() &&
                                     curEventNeeds->rows.offsets[id] != EventNeeds::unchanged);
        const bool isEv = fromEventNeeds || (id < data_->opIsEventOp.size() && data_->opIsEventOp[id] != 0);

        // 1. Per-workload P6A rising-carry live ticks.
        double blend = 0.0;
        for (std::size_t w = 0; w < nWl; ++w) {
            std::size_t hits = 0;
            if (!data_->workloads.empty()) {
                const auto& wl = data_->workloads[w];
                const std::size_t wEnd = std::min({words, bv.words.size(), wl.wordBegin + wl.wordCount});
                for (std::size_t wi = wl.wordBegin; wi < wEnd; ++wi) {
                    const Word mask = wlUseRising[w] ? data_->risingPhaseWords[wi]
                                    : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                    Word rawW = bv.words[wi];
                    if (!isEv && wlUseRising[w] && mask != 0 && rawW != 0) {
                        const Word validW = hasValidMask ? data_->validTransWords[wi] : allActiveWord;
                        rawW &= validW;
                        const Word missed = ~mask;
                        rawW = mask & (rawW | (missed + (rawW & missed)));
                    }
                    hits += static_cast<std::size_t>(std::popcount(rawW & mask));
                }
            } else {
                const std::size_t nW = std::min(words, bv.words.size());
                for (std::size_t wi = 0; wi < nW; ++wi)
                    hits += static_cast<std::size_t>(std::popcount(bv.words[wi]));
            }
            const double pk = std::clamp(static_cast<double>(hits) / static_cast<double>(wlDenom[w]), 0.0, 1.0);
            // Phase-7 P7A-m7b: Individual dead ops cost 0.0 ticks (never add 0.125 per op across 2.9M dead ops!).
            const double tk = (pk > 1e-6) ? (pk * bodyTicks) : 0.0;
            tbl.opWorkloadTicks[i * 4 + w] = static_cast<float>(tk);
            blend += tbl.workloadWeights[w] * tk;
        }
        tbl.opWorkloadTicks[i * 4 + 3] = static_cast<float>(blend);
        for (std::size_t w = nWl; w < 3; ++w)
            tbl.opWorkloadTicks[i * 4 + w] = static_cast<float>(blend);
        tbl.opLiveBlend[i] = static_cast<float>(blend);

        // 2. K-scenario active bitmask (fast cached copy when portable scenarios are fresh!).
        if (K == 0)
            continue;
        if (useCachedPortable && id < data_->portableOpRow.size()) {
            const auto row = data_->portableOpRow[id];
            if (row != Model::Data::noScenarioRow) {
                const std::size_t base = static_cast<std::size_t>(row) * data_->portableWordsPerOp;
                if (base < data_->portableOpBits.size()) {
                    tbl.opScenarioBits[i * 2] = data_->portableOpBits[base];
                    if (data_->portableWordsPerOp > 1 && base + 1 < data_->portableOpBits.size())
                        tbl.opScenarioBits[i * 2 + 1] = data_->portableOpBits[base + 1];
                }
            }
        } else {
            std::uint64_t lo = 0, hi = 0;
            for (std::size_t k = 0; k < K; ++k) {
                const auto& sl = slots[k];
                if (sl.wordIdx >= bv.words.size())
                    continue;
                Word wv = bv.words[sl.wordIdx];
                if (!isEv && hasRisingMask && sl.wordIdx < data_->risingPhaseWords.size() && wv != 0) {
                    const Word mask = data_->risingPhaseWords[sl.wordIdx];
                    if (mask != 0) {
                        const Word validW = hasValidMask ? data_->validTransWords[sl.wordIdx] : allActiveWord;
                        wv &= validW;
                        const Word missed = ~mask;
                        wv = mask & (wv | (missed + (wv & missed)));
                    }
                }
                if ((wv >> sl.bitPos) & 1ULL) {
                    if (k < 64)
                        lo |= (1ULL << k);
                    else
                        hi |= (1ULL << (k - 64));
                }
            }
            tbl.opScenarioBits[i * 2] = lo;
            tbl.opScenarioBits[i * 2 + 1] = hi;
        }
    }
    return tbl;
}

RepCutCoherenceReport estimateRepCutCoherenceTraffic(const Model& model,
                                                     std::span<const ExportedStateTrafficDesc> exports,
                                                     std::uint32_t numIslands,
                                                     std::uint32_t lanesPerIsland)
{
    RepCutCoherenceReport rep;
    const std::size_t n = exports.size();
    rep.optimalOrder.resize(n);
    for (std::size_t i = 0; i < n; ++i)
        rep.optimalOrder[i] = static_cast<std::uint32_t>(i);
    if (n == 0 || numIslands == 0)
        return rep;

    std::vector<double> rates(n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& e = exports[i];
        const double p = (e.overrideToggleRate >= 0.0)
            ? std::clamp(e.overrideToggleRate, 0.0, 1.0)
            : (e.stateDecl ? model.stateToggleRatePerCycle(e.stateDecl) : 0.05);
        rates[i] = p;
        const std::uint64_t ownBit = (e.ownerIsland < 64u) ? (1ULL << e.ownerIsland) : 0ULL;
        const std::uint32_t remReaders = static_cast<std::uint32_t>(std::popcount(e.readerIslandMask & ~ownBit));
        if (e.isArray) {
            ++rep.exportedArrays;
            rep.expectedChangedLogicalBytes += p * static_cast<double>(e.byteSize);
            // Sparse array write-port touches ~1 cache line per active element write.
            rep.expectedRemoteClTransfers += p * static_cast<double>(remReaders);
            rep.naiveScatteredRemoteCl += p * static_cast<double>(remReaders);
        } else {
            ++rep.exportedScalars;
            rep.expectedChangedScalars += p;
            rep.expectedChangedLogicalBytes += p * static_cast<double>(e.byteSize);
            rep.naiveScatteredRemoteCl += p * static_cast<double>(remReaders);
        }
    }

    // Optimal physical layout order: group by (isArray, ownerLane, readerIslandMask, descending toggleRate)
    // so hot scalars shared by the same remote CCDs pack tightly onto shared 64-byte cache lines!
    std::ranges::stable_sort(rep.optimalOrder, [&](std::uint32_t a, std::uint32_t b) {
        const auto& ea = exports[a];
        const auto& eb = exports[b];
        if (ea.isArray != eb.isArray)
            return !ea.isArray; // scalars first
        if (ea.ownerLane != eb.ownerLane)
            return ea.ownerLane < eb.ownerLane;
        const std::uint64_t maskA = ea.readerIslandMask & ~((ea.ownerIsland < 64u) ? (1ULL << ea.ownerIsland) : 0ULL);
        const std::uint64_t maskB = eb.readerIslandMask & ~((eb.ownerIsland < 64u) ? (1ULL << eb.ownerIsland) : 0ULL);
        if (maskA != maskB)
            return maskA < maskB;
        return rates[a] > rates[b];
    });

    // Pack exported scalars per ownerLane into exact 64B cache lines and compute Astra §6.4 N_remoteCL.
    const std::uint32_t totalLanes = std::max<std::uint32_t>(1u, numIslands * std::max<std::uint32_t>(1u, lanesPerIsland));
    std::vector<double> laneCommitWork(totalLanes, 0.0);
    std::vector<double> islandImportCl(numIslands, 0.0);

    std::uint32_t curLane = UINT32_MAX;
    std::uint32_t curOwnerIsland = 0;
    std::uint32_t lineUsed = 0;
    double lineQuietProb = 1.0;
    std::uint64_t lineRemMask = 0;

    const auto flushLine = [&]() {
        if (lineUsed == 0)
            return;
        ++rep.scalarCacheLines;
        const double pDirty = std::clamp(1.0 - lineQuietProb, 0.0, 1.0);
        rep.expectedDirtyScalarLines += pDirty;
        const std::uint32_t dRem = static_cast<std::uint32_t>(std::popcount(lineRemMask));
        rep.expectedRemoteClTransfers += pDirty * static_cast<double>(dRem);
        if (curLane < totalLanes)
            laneCommitWork[curLane] += pDirty * 12.0 + 1.5; // dirty-word check + commit write
        for (std::uint64_t m = lineRemMask; m; m &= (m - 1)) {
            const unsigned dst = static_cast<unsigned>(std::countr_zero(m));
            if (dst < numIslands)
                islandImportCl[dst] += pDirty;
        }
        lineUsed = 0;
        lineQuietProb = 1.0;
        lineRemMask = 0;
    };

    for (const auto idx : rep.optimalOrder) {
        const auto& e = exports[idx];
        if (e.isArray) {
            const std::uint64_t ownBit = (e.ownerIsland < 64u) ? (1ULL << e.ownerIsland) : 0ULL;
            const std::uint64_t rem = e.readerIslandMask & ~ownBit;
            if (e.ownerLane < totalLanes)
                laneCommitWork[e.ownerLane] += rates[idx] * 24.0;
            for (std::uint64_t m = rem; m; m &= (m - 1)) {
                const unsigned dst = static_cast<unsigned>(std::countr_zero(m));
                if (dst < numIslands)
                    islandImportCl[dst] += rates[idx];
            }
            continue;
        }
        const std::uint32_t sz = std::max<std::uint32_t>(1u, e.byteSize);
        if (e.ownerLane != curLane) {
            flushLine();
            curLane = e.ownerLane;
            curOwnerIsland = e.ownerIsland;
        }
        if (lineUsed > 0 && lineUsed + sz > 64u)
            flushLine();
        lineUsed += std::min<std::uint32_t>(sz, 64u);
        lineQuietProb *= (1.0 - rates[idx]);
        const std::uint64_t ownBit = (curOwnerIsland < 64u) ? (1ULL << curOwnerIsland) : 0ULL;
        lineRemMask |= (e.readerIslandMask & ~ownBit);
        if (lineUsed >= 64u)
            flushLine();
    }
    flushLine();

    // Estimate worst-lane commit + pull + overlapped remote CL demand latency in Zen-4 ticks/cycle.
    const auto& priors = model.hwPriors();
    double maxLaneCommit = 0.0;
    for (double w : laneCommitWork)
        maxLaneCommit = std::max(maxLaneCommit, w);
    double maxIslandImport = 0.0;
    for (double cl : islandImportCl)
        maxIslandImport = std::max(maxIslandImport, cl);
    const double perCoreImportCl = maxIslandImport / static_cast<double>(std::max<std::uint32_t>(1u, lanesPerIsland));
    // Remote L3 miss (~sameLineRemoteIncrementalTicks * 2.5) overlapped by OoO MLP ~4 across 8 lanes:
    const double importTicks = perCoreImportCl * (priors.sameLineRemoteIncrementalTicks * 0.75);
    const double pullScanTicks = 300.0 + static_cast<double>(numIslands) * 35.0;
    rep.estimatedCommitPullTicks = maxLaneCommit + importTicks + pullScanTicks;
    return rep;
}

// ============================================================================
// Phase-8 P8A-1/2/3: Stable Region Keys, GrhCalMap01, Empirical-Bayes Silicon
// Calibration, Execution-Region RepCut Aux Terms, and JointActivityWorkspace
// ============================================================================

std::string extractStableRegionName(std::string_view symbolName, std::uint32_t depth)
{
    if (symbolName.empty() || depth == 0)
        return "<root>";
    std::string out;
    out.reserve(std::min<std::size_t>(symbolName.size(), 128));
    std::uint32_t parts = 0;
    std::size_t pos = 0;
    while (pos < symbolName.size() && parts < depth) {
        while (pos < symbolName.size() &&
               (symbolName[pos] == '$' || symbolName[pos] == '.' || symbolName[pos] == '/'))
            ++pos;
        if (pos >= symbolName.size())
            break;
        std::size_t end = pos;
        while (end < symbolName.size() &&
               symbolName[end] != '$' && symbolName[end] != '.' && symbolName[end] != '/')
            ++end;
        if (end > pos) {
            if (!out.empty())
                out.push_back('$');
            out.append(symbolName.substr(pos, end - pos));
            ++parts;
        }
        pos = end;
    }
    return out.empty() ? std::string("<root>") : out;
}

std::uint64_t computeStableRegionKey(std::string_view symbolName, std::uint32_t depth) noexcept
{
    std::uint64_t h = 14695981039346656037ULL;
    auto mix = [&](char ch) noexcept {
        h ^= static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
        h *= 1099511628211ULL;
    };
    if (symbolName.empty() || depth == 0) {
        for (char c : std::string_view("<root>"))
            mix(c);
        return h;
    }
    std::uint32_t parts = 0;
    std::size_t pos = 0;
    bool any = false;
    while (pos < symbolName.size() && parts < depth) {
        while (pos < symbolName.size() &&
               (symbolName[pos] == '$' || symbolName[pos] == '.' || symbolName[pos] == '/'))
            ++pos;
        if (pos >= symbolName.size())
            break;
        std::size_t end = pos;
        while (end < symbolName.size() &&
               symbolName[end] != '$' && symbolName[end] != '.' && symbolName[end] != '/')
            ++end;
        if (end > pos) {
            if (any)
                mix('$');
            for (std::size_t i = pos; i < end; ++i)
                mix(symbolName[i]);
            any = true;
            ++parts;
        }
        pos = end;
    }
    if (!any) {
        for (char c : std::string_view("<root>"))
            mix(c);
    }
    return h;
}

namespace {
constexpr char kCalMapMagic[12] = {'G', 'r', 'h', 'C', 'a', 'l', 'M', 'a', 'p', '0', '1', '\0'};

template <typename T>
bool writePod(std::ostream& os, const T& v)
{
    os.write(reinterpret_cast<const char*>(&v), static_cast<std::streamsize>(sizeof(T)));
    return static_cast<bool>(os);
}

template <typename T>
bool readPod(std::istream& is, T& v)
{
    is.read(reinterpret_cast<char*>(&v), static_cast<std::streamsize>(sizeof(T)));
    return static_cast<bool>(is);
}

bool parseHexU64(std::string_view text, std::uint64_t& out) noexcept
{
    if (text.starts_with("0x") || text.starts_with("0X"))
        text.remove_prefix(2);
    if (text.empty())
        return false;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out, 16);
    return ec == std::errc{} && ptr == text.data() + text.size();
}

double envBoolFlag(const char* name, bool defaultVal) noexcept
{
    const char* v = std::getenv(name);
    if (!v || !*v)
        return defaultVal ? 1.0 : 0.0;
    if (v[0] == '0' && v[1] == '\0')
        return 0.0;
    return 1.0;
}
} // namespace

bool writeCalMap01(const std::filesystem::path& path, const CalMapData& data)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    CalMapHeader hdr = data.header;
    hdr.version = 1;
    hdr.taskCount = static_cast<std::uint32_t>(data.tasks.size());
    hdr.regionCount = static_cast<std::uint32_t>(data.regions.size());
    hdr.entryCount = static_cast<std::uint32_t>(data.regionEntries.size());
    hdr.featureCount = static_cast<std::uint32_t>(data.featureEntries.size());

    out.write(kCalMapMagic, sizeof(kCalMapMagic));
    if (!writePod(out, hdr))
        return false;
    for (const auto& r : data.regions) {
        const auto len = static_cast<std::uint32_t>(r.name.size());
        if (!writePod(out, r.stableKey) || !writePod(out, r.parentKey) || !writePod(out, len))
            return false;
        if (len > 0)
            out.write(r.name.data(), static_cast<std::streamsize>(len));
    }
    if (!data.tasks.empty())
        out.write(reinterpret_cast<const char*>(data.tasks.data()),
                  static_cast<std::streamsize>(data.tasks.size() * sizeof(CalTaskRow)));
    if (!data.regionEntries.empty())
        out.write(reinterpret_cast<const char*>(data.regionEntries.data()),
                  static_cast<std::streamsize>(data.regionEntries.size() * sizeof(CalRegionEntry)));
    if (!data.featureEntries.empty())
        out.write(reinterpret_cast<const char*>(data.featureEntries.data()),
                  static_cast<std::streamsize>(data.featureEntries.size() * sizeof(CalFeatureEntry)));
    return static_cast<bool>(out);
}

bool readCalMap01(const std::filesystem::path& path, CalMapData& out)
{
    out = {};
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    char magic[12]{};
    in.read(magic, sizeof(magic));
    if (!in || std::memcmp(magic, kCalMapMagic, sizeof(magic)) != 0)
        return false;
    if (!readPod(in, out.header) || out.header.version != 1)
        return false;
    out.regions.resize(out.header.regionCount);
    for (auto& r : out.regions) {
        std::uint32_t len = 0;
        if (!readPod(in, r.stableKey) || !readPod(in, r.parentKey) || !readPod(in, len))
            return false;
        if (len > (1u << 20))
            return false;
        r.name.resize(len);
        if (len > 0 && !in.read(r.name.data(), static_cast<std::streamsize>(len)))
            return false;
    }
    out.tasks.resize(out.header.taskCount);
    if (!out.tasks.empty() &&
        !in.read(reinterpret_cast<char*>(out.tasks.data()),
                 static_cast<std::streamsize>(out.tasks.size() * sizeof(CalTaskRow))))
        return false;
    out.regionEntries.resize(out.header.entryCount);
    if (!out.regionEntries.empty() &&
        !in.read(reinterpret_cast<char*>(out.regionEntries.data()),
                 static_cast<std::streamsize>(out.regionEntries.size() * sizeof(CalRegionEntry))))
        return false;
    out.featureEntries.resize(out.header.featureCount);
    if (!out.featureEntries.empty() &&
        !in.read(reinterpret_cast<char*>(out.featureEntries.data()),
                 static_cast<std::streamsize>(out.featureEntries.size() * sizeof(CalFeatureEntry))))
        return false;
    return true;
}

bool writeRegionCalibration01(const std::filesystem::path& path, const RegionCalibrationData& data)
{
    std::ofstream out(path, std::ios::trunc);
    if (!out)
        return false;
    out << "#GrhRegionCalibration01\n";
    out << "#provenance semantic=0x" << std::hex << data.semanticFingerprint
        << " compiler=0x" << data.compilerFingerprint << std::dec
        << " threads=" << data.sourceThreads
        << " islands=" << data.sourceIslands
        << " ccds=" << data.sourcePhysicalCcds << "\n";
    out << std::fixed << std::setprecision(6)
        << "#priors localNotifyRun=" << data.priors.localNotifyRunTicks
        << " localNotifyLine=" << data.priors.localNotifyLineTicks
        << " boundaryCompare=" << data.priors.boundaryCompareTicks
        << " dispatchCheck=" << data.priors.dispatchCheckTicks
        << " branchMiss=" << data.priors.branchMissTicks
        << " sharedHelper=" << data.priors.sharedHelperTicks
        << " fallbackTable=" << data.priors.fallbackTableTicks << "\n";
    for (const auto& r : data.regions) {
        out << "R\t0x" << std::hex << r.stableKey << "\t0x" << r.parentKey << std::dec << "\t"
            << std::setprecision(6) << r.multiplier << "\t" << r.posteriorVariance << "\t"
            << r.effectiveSamples << "\t" << r.regionName << "\n";
    }
    for (const auto& s : data.states) {
        out << "S\t" << std::setprecision(6) << s.multiplier << "\t" << s.confidence << "\t"
            << s.stateSymbol << "\n";
    }
    return static_cast<bool>(out);
}

bool readRegionCalibration01(const std::filesystem::path& path, RegionCalibrationData& out)
{
    out = {};
    std::ifstream in(path);
    if (!in)
        return false;
    auto parseFiniteDouble = [](const std::string& s, double& dst) -> bool {
        if (s.empty()) return false;
        char* end = nullptr;
        errno = 0;
        const double v = std::strtod(s.c_str(), &end);
        if (errno != 0 || end == s.c_str() || *end != '\0' || !std::isfinite(v))
            return false;
        dst = v;
        return true;
    };
    auto parseStrictU32 = [](const char* s, std::uint32_t& dst) -> bool {
        if (!s || !*s) return false;
        char* end = nullptr;
        errno = 0;
        const unsigned long v = std::strtoul(s, &end, 10);
        if (errno != 0 || end == s || *end != '\0' || v > UINT32_MAX)
            return false;
        dst = static_cast<std::uint32_t>(v);
        return true;
    };
    std::string line;
    bool sawMagic = false;
    bool sawData = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty())
            continue;
        if (!sawMagic) {
            if (line != "#GrhRegionCalibration01")
                return false;
            sawMagic = true;
            continue;
        }
        if (line.starts_with("#provenance")) {
            std::istringstream ss(line.substr(11));
            std::string tok;
            while (ss >> tok) {
                if (tok.starts_with("semantic=")) {
                    if (!parseHexU64(tok.substr(9), out.semanticFingerprint)) return false;
                } else if (tok.starts_with("compiler=")) {
                    if (!parseHexU64(tok.substr(9), out.compilerFingerprint)) return false;
                } else if (tok.starts_with("threads=")) {
                    if (!parseStrictU32(tok.c_str() + 8, out.sourceThreads)) return false;
                } else if (tok.starts_with("islands=")) {
                    if (!parseStrictU32(tok.c_str() + 8, out.sourceIslands)) return false;
                } else if (tok.starts_with("ccds=")) {
                    if (!parseStrictU32(tok.c_str() + 5, out.sourcePhysicalCcds)) return false;
                }
            }
            continue;
        }
        if (line.starts_with("#priors")) {
            std::istringstream ss(line.substr(7));
            std::string tok;
            while (ss >> tok) {
                auto eqPos = tok.find('=');
                if (eqPos == std::string::npos)
                    return false;
                const std::string_view k(tok.data(), eqPos);
                double rawVal = 0.0;
                if (!parseFiniteDouble(tok.substr(eqPos + 1), rawVal) || rawVal < 0.0)
                    return false;
                sawData = true;
                if (k == "localNotifyRun") out.priors.localNotifyRunTicks = rawVal;
                else if (k == "localNotifyLine") out.priors.localNotifyLineTicks = rawVal;
                else if (k == "boundaryCompare") out.priors.boundaryCompareTicks = rawVal;
                else if (k == "dispatchCheck") out.priors.dispatchCheckTicks = rawVal;
                else if (k == "branchMiss") out.priors.branchMissTicks = rawVal;
                else if (k == "sharedHelper") out.priors.sharedHelperTicks = rawVal;
                else if (k == "fallbackTable") out.priors.fallbackTableTicks = rawVal;
            }
            continue;
        }
        if (line[0] == '#')
            continue;
        if (line.starts_with("R\t")) {
            std::istringstream ss(line.substr(2));
            std::string kHex, pHex, multS, varS, effS;
            if (!std::getline(ss, kHex, '\t') || !std::getline(ss, pHex, '\t') ||
                !std::getline(ss, multS, '\t') || !std::getline(ss, varS, '\t') ||
                !std::getline(ss, effS, '\t'))
                return false;
            CalibratedRegion r;
            double multD = 0.0, varD = 0.0, effD = 0.0;
            if (!parseHexU64(kHex, r.stableKey) || !parseHexU64(pHex, r.parentKey) ||
                !parseFiniteDouble(multS, multD) || !parseFiniteDouble(varS, varD) ||
                !parseFiniteDouble(effS, effD) || multD <= 0.0 || varD < 0.0 || effD < 0.0)
                return false;
            r.multiplier = static_cast<float>(multD);
            r.posteriorVariance = static_cast<float>(varD);
            r.effectiveSamples = static_cast<float>(effD);
            std::getline(ss, r.regionName);
            out.regions.push_back(std::move(r));
            sawData = true;
        } else if (line.starts_with("S\t")) {
            std::istringstream ss(line.substr(2));
            std::string multS, confS;
            if (!std::getline(ss, multS, '\t') || !std::getline(ss, confS, '\t'))
                return false;
            CalibratedState s;
            double multD = 0.0, confD = 0.0;
            if (!parseFiniteDouble(multS, multD) || !parseFiniteDouble(confS, confD) ||
                multD <= 0.0 || confD < 0.0)
                return false;
            s.multiplier = static_cast<float>(multD);
            s.confidence = static_cast<float>(confD);
            std::getline(ss, s.stateSymbol);
            if (s.stateSymbol.empty())
                return false;
            out.states.push_back(std::move(s));
            sawData = true;
        } else {
            return false;
        }
    }
    return sawMagic && sawData;
}

bool Model::hasSiliconCalibration() const noexcept
{
    return data_ && data_->hasSiliconCalibration;
}

double Model::calibratedBodyTicks(core::OperationId operation) const noexcept
{
    if (!data_ || !operation)
        return 1.0;
    const auto id = data_->operations.find(data_->graph, operation);
    const double raw = (id && id < data_->opZen4BodyTicks.size())
        ? static_cast<double>(data_->opZen4BodyTicks[id])
        : static_cast<double>(std::max<std::size_t>(1, size(operation)));
    if (data_->hasSiliconCalibration && id && id < data_->opCalMultiplier.size())
        return raw * static_cast<double>(data_->opCalMultiplier[id]);
    return raw;
}

double Model::calibrationConfidence(core::OperationId operation) const noexcept
{
    if (!data_ || !data_->hasSiliconCalibration || !operation)
        return 0.0;
    const auto id = data_->operations.find(data_->graph, operation);
    return (id && id < data_->opCalConfidence.size()) ? static_cast<double>(data_->opCalConfidence[id]) : 0.0;
}

const CalibratedPhysicalPriors& Model::calibratedPhysicalPriors() const noexcept
{
    static const CalibratedPhysicalPriors kDefault{};
    return data_ ? data_->calibratedPriors : kDefault;
}

SiliconCalibrationStats Model::loadSiliconCalibration(const core::Graph& graph,
                                                      const std::filesystem::path& calibrationPath,
                                                      const SiliconCalibrationOptions& options)
{
    SiliconCalibrationStats stats;
    if (!data_)
        return stats;
    RegionCalibrationData cal;
    if (!readRegionCalibration01(calibrationPath, cal))
        return stats;
    if (options.requireSemanticMatch && options.expectedSemanticFingerprint != 0 &&
        cal.semanticFingerprint != 0 && cal.semanticFingerprint != options.expectedSemanticFingerprint)
        return stats;
    if (!options.allowTopologyTransfer && cal.sourceThreads > 0 &&
        cal.sourceThreads != data_->targetTopology.simThreads)
        return stats;

    if (data_.use_count() > 1)
        data_ = std::make_shared<Data>(*data_);
    auto& data = *data_;
    const std::size_t numOps = data.needed.offsets.size();
    data.opCalMultiplier.assign(numOps, 1.0f);
    data.opCalConfidence.assign(numOps, 0.0f);
    data.calibratedPriors = cal.priors;
    data.hasSiliconCalibration = true;

    std::unordered_map<std::uint64_t, const CalibratedRegion*> regionByKey;
    regionByKey.reserve(cal.regions.size() * 2 + 1);
    for (const auto& r : cal.regions)
        regionByKey[r.stableKey] = &r;
    std::unordered_map<std::string_view, const CalibratedState*> stateBySym;
    stateBySym.reserve(cal.states.size() * 2 + 1);
    for (const auto& s : cal.states)
        stateBySym[s.stateSymbol] = &s;

    const double trust = std::clamp(options.residualTrust, 0.0, 1.0);
    const double loM = std::max(0.1, options.minMultiplier);
    const double hiM = std::max(loM, options.maxMultiplier);
    auto lookupStateMult = [&](std::string_view sym) -> std::pair<double, double> {
        if (const auto it = stateBySym.find(sym); it != stateBySym.end()) {
            const double raw = std::clamp(static_cast<double>(it->second->multiplier), loM, hiM);
            const double c = std::clamp(static_cast<double>(it->second->confidence), 0.0, 1.0);
            return {1.0 + trust * (raw - 1.0), c};
        }
        for (std::uint32_t d : {4u, 3u, 2u, 1u}) {
            const auto key = computeStableRegionKey(sym, d);
            if (const auto it = regionByKey.find(key); it != regionByKey.end()) {
                const double raw = std::clamp(static_cast<double>(it->second->multiplier), loM, hiM);
                const double eff = std::max(0.0, static_cast<double>(it->second->effectiveSamples));
                const double conf = eff / (eff + 4.0);
                return {1.0 + trust * (raw - 1.0), conf};
            }
        }
        return {1.0, 0.0};
    };

    // 1. Resolve state declaration multipliers by stable RTL symbol / region key.
    std::unordered_map<std::uint32_t, std::pair<double, double>> declMult;
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind != grh::op::registerDecl && kind != grh::op::latch)
            continue;
        const auto symId = graph.operationSymbol(op);
        if (!symId.valid())
            continue;
        const auto sym = graph.symbolText(symId);
        const auto mc = lookupStateMult(sym);
        if (mc.second > 0.0 || std::abs(mc.first - 1.0) > 1e-6) {
            declMult[op.index] = mc;
            ++stats.stateDeclsMatched;
        }
    }

    // 2. Assign state writers, state readers, and DPIs directly.
    std::vector<std::uint8_t> hasDirect(numOps, 0);
    for (const auto op : graph.operations()) {
        const auto ord = data.operations.find(data.graph, op);
        if (!ord || ord >= numOps)
            continue;
        const auto kind = graph.opKind(op);
        core::OperationId decl{};
        if (sim::isWriter(kind)) {
            decl = sim::writerTarget(graph, op);
        } else if (kind == grh::op::registerReadPort || kind == grh::op::registerReadArrayPort ||
                   kind == grh::op::latchReadPort) {
            decl = partition::stateDeclaration(graph, op);
        }
        if (decl) {
            if (const auto it = declMult.find(decl.index); it != declMult.end()) {
                data.opCalMultiplier[ord] = static_cast<float>(it->second.first);
                data.opCalConfidence[ord] = static_cast<float>(it->second.second);
                hasDirect[ord] = 1;
            }
        } else if (kind == grh::op::dpicCall || kind == sim::op::dpicCall) {
            if (const auto attr = graph.opAttrRange(op).find("targetImportSymbol")) {
                const auto mc = lookupStateMult(attr->value().asString());
                if (mc.second > 0.0 || std::abs(mc.first - 1.0) > 1e-6) {
                    data.opCalMultiplier[ord] = static_cast<float>(mc.first);
                    data.opCalConfidence[ord] = static_cast<float>(mc.second);
                    hasDirect[ord] = 1;
                }
            }
        }
    }

    // 3. Propagate calibrated region multipliers backward into combinational cones (single reverse pass).
    const auto allOps = graph.operations();
    for (std::size_t idx = allOps.size(); idx-- > 0;) {
        const auto op = allOps[idx];
        const auto ord = data.operations.find(data.graph, op);
        if (!ord || ord >= numOps || hasDirect[ord])
            continue;
        double wSum = 0.0;
        double mSum = 0.0;
        double cSum = 0.0;
        for (const auto res : graph.opResults(op)) {
            for (const auto user : graph.valueUsers(res)) {
                const auto uOrd = data.operations.find(data.graph, user.operation);
                if (!uOrd || uOrd >= numOps)
                    continue;
                if (data.opCalConfidence[uOrd] <= 0.0f && std::abs(data.opCalMultiplier[uOrd] - 1.0f) <= 1e-6f)
                    continue;
                const double w = (uOrd < data.opZen4BodyTicks.size())
                    ? std::max(0.25, static_cast<double>(data.opZen4BodyTicks[uOrd]))
                    : 1.0;
                wSum += w;
                mSum += w * static_cast<double>(data.opCalMultiplier[uOrd]);
                cSum += w * static_cast<double>(data.opCalConfidence[uOrd]);
            }
        }
        if (wSum > 0.0) {
            data.opCalMultiplier[ord] = static_cast<float>(std::clamp(mSum / wSum, loM, hiM));
            data.opCalConfidence[ord] = static_cast<float>(std::clamp(cSum / wSum, 0.0, 1.0));
        }
    }

    double sumM = 0.0;
    double minM = hiM;
    double maxM = loM;
    for (std::size_t ord = 1; ord < numOps; ++ord) {
        if (data.opCalConfidence[ord] > 0.0f || std::abs(data.opCalMultiplier[ord] - 1.0f) > 1e-6f) {
            const double m = static_cast<double>(data.opCalMultiplier[ord]);
            sumM += m;
            minM = std::min(minM, m);
            maxM = std::max(maxM, m);
            ++stats.opsCalibrated;
        }
    }
    stats.regionsLoaded = cal.regions.size();
    stats.statesLoaded = cal.states.size();
    stats.meanMultiplier = (stats.opsCalibrated > 0) ? (sumM / static_cast<double>(stats.opsCalibrated)) : 1.0;
    stats.minAppliedMultiplier = (stats.opsCalibrated > 0) ? minM : 1.0;
    stats.maxAppliedMultiplier = (stats.opsCalibrated > 0) ? maxM : 1.0;
    stats.valid = true;
    data.portableDirty = true;
    ++data.costEpoch.semanticEpoch;
    return stats;
}

RepCutScenarioTable Model::buildRepCutScenarioTable(const core::Graph& graph,
                                                    std::span<const core::OperationId> ops,
                                                    const RepCutCostOptions& options) const
{
    RepCutScenarioTable tbl = buildRepCutScenarioTable(ops, options.scenarios);
    if (!data_ || ops.empty())
        return tbl;

    // If caller explicitly disabled silicon calibration on a calibrated model, restore raw body ticks.
    if (!options.siliconCalibration && data_->hasSiliconCalibration) {
        for (std::size_t i = 0; i < ops.size(); ++i) {
            const double raw = zen4OpBodyTicks(ops[i]);
            const double cal = std::max(1e-9, static_cast<double>(tbl.opActiveTicks[i]));
            const double ratio = raw / cal;
            tbl.opActiveTicks[i] = static_cast<float>(raw);
            for (std::size_t w = 0; w < 4; ++w)
                tbl.opWorkloadTicks[i * 4 + w] = static_cast<float>(tbl.opWorkloadTicks[i * 4 + w] * ratio);
            tbl.opLiveBlend[i] = tbl.opWorkloadTicks[i * 4 + 3];
        }
    }

    const bool usePhysical = options.physicalNotifications &&
                             (envBoolFlag("GRHSIM_REPCUT_PHYSICAL_COST", true) > 0.5);
    const bool useCompanion = options.provisionalCover &&
                              (envBoolFlag("GRHSIM_REPCUT_COMPANION_COST", true) > 0.5);
    const double trust = std::clamp(options.analyticalTrust, 0.0, 1.0);
    if ((!usePhysical && !useCompanion) || trust <= 0.0)
        return tbl;

    const std::size_t words = data_->needed.wordsPerRow;
    const bool hasRisingMask = (data_->risingPhaseWords.size() >= words && words > 0);
    const bool hasValidMask = (data_->validTransWords.size() >= words && words > 0);
    const std::size_t nWl = data_->workloads.empty() ? 1u : std::min<std::size_t>(3, data_->workloads.size());
    const std::size_t K = tbl.numScenarios;

    std::size_t maxOpIdx = 0;
    for (const auto op : ops)
        maxOpIdx = std::max<std::size_t>(maxOpIdx, op.index);
    constexpr std::uint32_t kNoUnit = std::numeric_limits<std::uint32_t>::max();
    std::vector<std::uint32_t> opToUnit(maxOpIdx + 1, kNoUnit);
    for (std::size_t i = 0; i < ops.size(); ++i)
        opToUnit[ops[i].index] = static_cast<std::uint32_t>(i);

    // Precompute per-workload denominators matching buildRepCutScenarioTable.
    std::array<std::size_t, 4> wlDenom{};
    std::array<bool, 4> wlUseRising{};
    for (std::size_t w = 0; w < nWl; ++w) {
        if (!data_->workloads.empty()) {
            const auto& wl = data_->workloads[w];
            const std::size_t wEnd = std::min(words, wl.wordBegin + wl.wordCount);
            wlUseRising[w] = hasRisingMask && (wl.validRising > 0);
            std::size_t d = 0;
            for (std::size_t wi = wl.wordBegin; wi < wEnd; ++wi) {
                const Word mask = wlUseRising[w] ? data_->risingPhaseWords[wi]
                                : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                d += static_cast<std::size_t>(std::popcount(mask));
            }
            wlDenom[w] = (d > 0) ? d : std::max<std::size_t>(1, wl.validTransitions);
        } else {
            wlUseRising[w] = false;
            wlDenom[w] = std::max<std::size_t>(1, data_->needed.samples);
        }
    }

    // Reconstruct the exact K scenario slots used in tbl (when portableSlots exist).
    std::vector<PortableScenarioSlot> slots;
    if (K > 0) {
        if (data_->hasPortableScenarios && data_->portableSlots.size() >= K) {
            slots.assign(data_->portableSlots.begin(), data_->portableSlots.begin() + static_cast<std::ptrdiff_t>(K));
        } else if (words > 0) {
            const std::size_t totalWl = data_->workloads.empty() ? 1u : data_->workloads.size();
            for (std::size_t wlIdx = 0; wlIdx < totalWl && slots.size() < K; ++wlIdx) {
                const std::size_t wBeg = data_->workloads.empty() ? 0u : data_->workloads[wlIdx].wordBegin;
                const std::size_t wEnd = data_->workloads.empty()
                    ? words
                    : std::min(words, data_->workloads[wlIdx].wordBegin + data_->workloads[wlIdx].wordCount);
                const bool useRising = hasRisingMask && (data_->workloads.empty() || data_->workloads[wlIdx].validRising > 0);
                std::vector<PortableScenarioSlot> cand;
                for (std::size_t wi = wBeg; wi < wEnd; ++wi) {
                    Word m = useRising ? data_->risingPhaseWords[wi]
                           : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                    for (; m; m &= (m - 1)) {
                        cand.push_back({static_cast<std::uint32_t>(wi),
                                        static_cast<std::uint8_t>(std::countr_zero(m)),
                                        static_cast<std::uint16_t>(wlIdx)});
                    }
                }
                if (cand.empty())
                    continue;
                const std::size_t quota = std::max<std::size_t>(1, (K + totalWl - 1) / totalWl);
                const std::size_t take = std::min({quota, cand.size(), K - slots.size()});
                for (std::size_t j = 0; j < take; ++j)
                    slots.push_back(cand[(j * cand.size()) / take]);
            }
        }
    }

    const auto& priors = data_->calibratedPriors;
    std::vector<std::vector<RepCutCostTerm>> perUnitTerms(ops.size());
    auto appendAuxTerm = [&](std::size_t ownerUnit, CostTermKind kind, double activeTicks,
                             const std::array<double, 4>& wlTicks, std::uint64_t lo, std::uint64_t hi) {
        if (activeTicks <= 1e-6 || wlTicks[3] <= 1e-6)
            return;
        const auto auxIdx = static_cast<std::uint32_t>(tbl.auxiliaryScenarioBits.size() / 2);
        tbl.auxiliaryScenarioBits.push_back(lo);
        tbl.auxiliaryScenarioBits.push_back(hi);
        for (std::size_t w = 0; w < 4; ++w)
            tbl.auxiliaryWorkloadTicks.push_back(static_cast<float>(wlTicks[w]));
        perUnitTerms[ownerUnit].push_back({static_cast<std::uint32_t>(ownerUnit), auxIdx,
                                           static_cast<float>(activeTicks), kind});
    };

    for (std::size_t i = 0; i < ops.size(); ++i) {
        const auto op = ops[i];
        const auto resSpan = graph.opResults(op);
        if (resSpan.size() != 1)
            continue;
        const auto resVal = resSpan.front();

        // Count in-compute consumers & detect deterministic degree-1 combinational chain.
        std::uint32_t consumerCount = 0;
        std::uint32_t soleConsumerUnit = kNoUnit;
        for (const auto user : graph.valueUsers(resVal)) {
            if (user.operation.index <= maxOpIdx) {
                const auto u = opToUnit[user.operation.index];
                if (u != kNoUnit && u != i) {
                    ++consumerCount;
                    soleConsumerUnit = u;
                }
            }
        }

        // 1. Physical intra-CCD notification scatter (multi-consumer value change publication).
        if (usePhysical && consumerCount >= 2 && words > 0) {
            const auto chgView = chg(resVal);
            if (!chgView.words.empty()) {
                // Distinct-bucket occupancy E[N_distinct] = m * (1 - (1 - 1/m)^d) for intra-CCD bytes & CLs.
                const double d = static_cast<double>(consumerCount);
                constexpr double kBucketsBytes = 16.0;
                constexpr double kBucketsLines = 6.0;
                const double estBytes = kBucketsBytes * (1.0 - std::pow(1.0 - 1.0 / kBucketsBytes, d));
                const double estLines = kBucketsLines * (1.0 - std::pow(1.0 - 1.0 / kBucketsLines, d));
                const double activeNotifyTicks = trust * (
                    priors.boundaryCompareTicks +
                    priors.localNotifyRunTicks * (0.5 * estBytes) +
                    priors.localNotifyLineTicks * (0.35 * estLines));
                if (activeNotifyTicks > 1e-6) {
                    std::array<double, 4> wlT{};
                    double blend = 0.0;
                    for (std::size_t w = 0; w < nWl; ++w) {
                        std::size_t hits = 0;
                        if (!data_->workloads.empty()) {
                            const auto& wl = data_->workloads[w];
                            const std::size_t wEnd = std::min({words, chgView.words.size(), wl.wordBegin + wl.wordCount});
                            for (std::size_t wi = wl.wordBegin; wi < wEnd; ++wi) {
                                const Word mask = wlUseRising[w] ? data_->risingPhaseWords[wi]
                                                : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                                Word rawW = chgView.words[wi];
                                if (wlUseRising[w] && mask != 0 && rawW != 0) {
                                    const Word validW = hasValidMask ? data_->validTransWords[wi] : allActiveWord;
                                    rawW &= validW;
                                    const Word missed = ~mask;
                                    rawW = mask & (rawW | (missed + (rawW & missed)));
                                }
                                hits += static_cast<std::size_t>(std::popcount(rawW & mask));
                            }
                        } else {
                            const std::size_t nW = std::min(words, chgView.words.size());
                            for (std::size_t wi = 0; wi < nW; ++wi)
                                hits += static_cast<std::size_t>(std::popcount(chgView.words[wi]));
                        }
                        const double pk = std::clamp(static_cast<double>(hits) / static_cast<double>(wlDenom[w]), 0.0, 1.0);
                        wlT[w] = (pk > 1e-6) ? (pk * activeNotifyTicks) : 0.0;
                        blend += tbl.workloadWeights[w] * wlT[w];
                    }
                    wlT[3] = blend;
                    for (std::size_t w = nWl; w < 3; ++w)
                        wlT[w] = blend;
                    std::uint64_t lo = 0, hi = 0;
                    for (std::size_t k = 0; k < slots.size(); ++k) {
                        const auto& sl = slots[k];
                        if (sl.wordIdx >= chgView.words.size())
                            continue;
                        Word wv = chgView.words[sl.wordIdx];
                        if (hasRisingMask && sl.wordIdx < data_->risingPhaseWords.size() && wv != 0) {
                            const Word mask = data_->risingPhaseWords[sl.wordIdx];
                            if (mask != 0) {
                                const Word validW = hasValidMask ? data_->validTransWords[sl.wordIdx] : allActiveWord;
                                wv &= validW;
                                const Word missed = ~mask;
                                wv = mask & (wv | (missed + (wv & missed)));
                            }
                        }
                        if ((wv >> sl.bitPos) & 1ULL) {
                            if (k < 64) lo |= (1ULL << k);
                            else hi |= (1ULL << (k - 64));
                        }
                    }
                    appendAuxTerm(i, CostTermKind::NotificationLine, activeNotifyTicks, wlT, lo, hi);
                }
            }
        }

        // 2. Provisional degree-1 combinational chain companion execution (gamma_S = 1.0).
        if (useCompanion && consumerCount == 1 && soleConsumerUnit != kNoUnit && words > 0) {
            const auto idU = data_->operations.find(data_->graph, op);
            const auto idV = data_->operations.find(data_->graph, ops[soleConsumerUnit]);
            const bool uEv = (idU && idU < data_->opIsEventOp.size() && data_->opIsEventOp[idU] != 0) ||
                             (idU && idU < data_->opIsExternal.size() && data_->opIsExternal[idU] != 0);
            const bool vEv = (idV && idV < data_->opIsEventOp.size() && data_->opIsEventOp[idV] != 0) ||
                             (idV && idV < data_->opIsExternal.size() && data_->opIsExternal[idV] != 0);
            if (!uEv && !vEv) {
                const auto bvU = foldedNeed(op);
                const auto bvV = foldedNeed(ops[soleConsumerUnit]);
                const double bodyU = trust * static_cast<double>(tbl.opActiveTicks[i]);
                if (!bvU.words.empty() && !bvV.words.empty() && bodyU > 1e-6) {
                    std::array<double, 4> wlT{};
                    double blend = 0.0;
                    for (std::size_t w = 0; w < nWl; ++w) {
                        std::size_t extraHits = 0;
                        if (!data_->workloads.empty()) {
                            const auto& wl = data_->workloads[w];
                            const std::size_t wEnd = std::min({words, bvU.words.size(), bvV.words.size(),
                                                               wl.wordBegin + wl.wordCount});
                            for (std::size_t wi = wl.wordBegin; wi < wEnd; ++wi) {
                                const Word mask = wlUseRising[w] ? data_->risingPhaseWords[wi]
                                                : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                                Word wU = bvU.words[wi];
                                Word wV = bvV.words[wi];
                                if (wlUseRising[w] && mask != 0) {
                                    const Word validW = hasValidMask ? data_->validTransWords[wi] : allActiveWord;
                                    const Word missed = ~mask;
                                    if (wU != 0) {
                                        wU &= validW;
                                        wU = mask & (wU | (missed + (wU & missed)));
                                    }
                                    if (wV != 0) {
                                        wV &= validW;
                                        wV = mask & (wV | (missed + (wV & missed)));
                                    }
                                }
                                extraHits += static_cast<std::size_t>(std::popcount((wV & ~wU) & mask));
                            }
                        } else {
                            const std::size_t nW = std::min({words, bvU.words.size(), bvV.words.size()});
                            for (std::size_t wi = 0; wi < nW; ++wi)
                                extraHits += static_cast<std::size_t>(std::popcount(bvV.words[wi] & ~bvU.words[wi]));
                        }
                        const double pExtra = std::clamp(static_cast<double>(extraHits) / static_cast<double>(wlDenom[w]), 0.0, 1.0);
                        wlT[w] = (pExtra > 1e-6) ? (pExtra * bodyU) : 0.0;
                        blend += tbl.workloadWeights[w] * wlT[w];
                    }
                    if (blend > 1e-6) {
                        wlT[3] = blend;
                        for (std::size_t w = nWl; w < 3; ++w)
                            wlT[w] = blend;
                        const std::uint64_t lo = tbl.opScenarioBits[soleConsumerUnit * 2] & ~tbl.opScenarioBits[i * 2];
                        const std::uint64_t hi = tbl.opScenarioBits[soleConsumerUnit * 2 + 1] & ~tbl.opScenarioBits[i * 2 + 1];
                        appendAuxTerm(i, CostTermKind::Companion, bodyU, wlT, lo, hi);
                    }
                }
            }
        }
    }

    // Compact per-unit auxiliary terms into CSR termOffsets.
    std::size_t totalTerms = 0;
    for (const auto& v : perUnitTerms)
        totalTerms += v.size();
    if (totalTerms > 0) {
        tbl.termOffsets.resize(ops.size() + 1, 0u);
        tbl.auxiliaryTerms.reserve(totalTerms);
        for (std::size_t i = 0; i < ops.size(); ++i) {
            tbl.termOffsets[i] = static_cast<std::uint32_t>(tbl.auxiliaryTerms.size());
            for (const auto& t : perUnitTerms[i])
                tbl.auxiliaryTerms.push_back(t);
        }
        tbl.termOffsets[ops.size()] = static_cast<std::uint32_t>(tbl.auxiliaryTerms.size());
    }
    return tbl;
}

bool Model::supportsJointActivityCover() const noexcept
{
    return data_ && data_->needed.wordsPerRow > 0 && data_->needed.samples > 0;
}

JointActivityWorkspace Model::makeJointActivityWorkspace(const JointCoverOptions& options) const
{
    JointActivityWorkspace ws;
    ws.model_ = this;
    ws.options_ = options;
    if (!supportsJointActivityCover())
        return ws;

    const std::size_t words = data_->needed.wordsPerRow;
    const bool hasRisingMask = (data_->risingPhaseWords.size() >= words);
    const bool hasValidMask = (data_->validTransWords.size() >= words);
    const std::size_t nWl = data_->workloads.empty() ? 1u : std::min<std::size_t>(3, data_->workloads.size());
    const auto wts = workloadWeights();

    ws.valid_ = true;
    ws.numWorkloads_ = nWl;
    ws.wordsPerRow_ = words;
    double wSum = 0.0;
    for (std::size_t w = 0; w < nWl; ++w) {
        ws.wlWeights_[w] = wts[w];
        wSum += wts[w];
        if (!data_->workloads.empty()) {
            const auto& wl = data_->workloads[w];
            ws.wlWordBegin_[w] = wl.wordBegin;
            ws.wlWordEnd_[w] = std::min(words, wl.wordBegin + wl.wordCount);
            const bool useRising = hasRisingMask && (wl.validRising > 0);
            std::size_t d = 0;
            for (std::size_t wi = ws.wlWordBegin_[w]; wi < ws.wlWordEnd_[w]; ++wi) {
                const Word mask = useRising ? data_->risingPhaseWords[wi]
                                : (hasValidMask ? data_->validTransWords[wi] : allActiveWord);
                d += static_cast<std::size_t>(std::popcount(mask));
            }
            ws.wlSamples_[w] = static_cast<std::uint32_t>(std::max<std::size_t>(1, d));
        } else {
            ws.wlWordBegin_[w] = 0;
            ws.wlWordEnd_[w] = words;
            ws.wlSamples_[w] = static_cast<std::uint32_t>(std::max<std::size_t>(1, data_->needed.samples));
        }
    }
    if (wSum > 0.0) {
        for (std::size_t w = 0; w < nWl; ++w)
            ws.wlWeights_[w] /= wSum;
    }
    return ws;
}

std::span<const std::uint64_t> JointActivityWorkspace::activityWords(CoverId id) const noexcept
{
    if (!valid_ || id >= covers_.size())
        return {};
    return {words_.data() + static_cast<std::size_t>(id) * wordsPerRow_, wordsPerRow_};
}

void JointActivityWorkspace::reserveCovers(std::size_t expectedCovers)
{
    covers_.reserve(expectedCovers);
    if (wordsPerRow_ > 0)
        words_.reserve(expectedCovers * wordsPerRow_);
}

std::uint64_t JointActivityWorkspace::signatureHash(CoverId id) const noexcept
{
    if (!valid_ || id >= covers_.size())
        return 0ULL;
    const std::uint64_t* row = words_.data() + static_cast<std::size_t>(id) * wordsPerRow_;
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t wi = 0; wi < wordsPerRow_; ++wi) {
        std::uint64_t x = row[wi];
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        h ^= x;
        h *= 1099511628211ULL;
    }
    return h;
}

double JointActivityWorkspace::meanWakeProb(CoverId id) const noexcept
{
    if (!valid_ || id >= covers_.size())
        return 0.0;
    const auto& ca = covers_[id];
    double acc = 0.0;
    for (std::size_t w = 0; w < numWorkloads_; ++w)
        acc += wlWeights_[w] * (static_cast<double>(ca.hits[w]) / static_cast<double>(wlSamples_[w]));
    return std::clamp(acc, 0.0, 1.0);
}

bool JointActivityWorkspace::isAlwaysCold(CoverId id) const noexcept
{
    if (!valid_ || id >= covers_.size())
        return true;
    const auto& ca = covers_[id];
    for (std::size_t w = 0; w < numWorkloads_; ++w) {
        if (ca.hits[w] > 0)
            return false;
    }
    return true;
}

JointActivityWorkspace::CoverId JointActivityWorkspace::makeCover(std::span<const core::OperationId> members,
                                                                  double activeBodyTicksOverride)
{
    const auto id = static_cast<CoverId>(covers_.size());
    CoverActivity ca;
    ca.id = id;
    ca.memberCount = static_cast<std::uint32_t>(members.size());
    ca.maxUnion = {1.0, 1.0, 1.0};
    words_.resize(words_.size() + wordsPerRow_, 0ULL);
    if (!valid_ || !model_ || !model_->data_ || members.empty()) {
        covers_.push_back(ca);
        return id;
    }

    const auto& data = *model_->data_;
    const auto* curEv = model_->eventNeeds_.get();
    const bool hasRisingMask = (data.risingPhaseWords.size() >= wordsPerRow_);
    const bool hasValidMask = (data.validTransWords.size() >= wordsPerRow_);
    std::uint64_t* dst = words_.data() + static_cast<std::size_t>(id) * wordsPerRow_;

    auto maxDeltaForProb = [&](double p) noexcept -> double {
        if (p <= 1e-9)
            return options_.protectColdMembers ? 0.0 : 0.002;
        if (p <= 0.05)
            return std::min(0.005, 0.10 * p);
        if (p <= 0.50)
            return std::min(0.02, 0.10 * p);
        return std::min(0.05, 0.10 * p);
    };

    double sumBody = 0.0;
    for (const auto op : members) {
        const auto ord = data.operations.find(data.graph, op);
        const double opBody = model_->calibratedBodyTicks(op);
        sumBody += opBody;
        const auto bv = model_->foldedNeed(op);
        const bool fromEv = (curEv && ord < curEv->rows.offsets.size() &&
                             curEv->rows.offsets[ord] != Model::EventNeeds::unchanged);
        const bool isEv = fromEv || (ord && ord < data.opIsEventOp.size() && data.opIsEventOp[ord] != 0);

        for (std::size_t w = 0; w < numWorkloads_; ++w) {
            const bool useRising = !data.workloads.empty() && hasRisingMask && (data.workloads[w].validRising > 0);
            std::size_t opHits = 0;
            const std::size_t wEnd = std::min(wlWordEnd_[w], bv.words.size());
            for (std::size_t wi = wlWordBegin_[w]; wi < wEnd; ++wi) {
                const Word mask = useRising ? data.risingPhaseWords[wi]
                                : (hasValidMask ? data.validTransWords[wi] : allActiveWord);
                Word rawW = bv.words[wi];
                if (!isEv && useRising && mask != 0 && rawW != 0) {
                    const Word validW = hasValidMask ? data.validTransWords[wi] : allActiveWord;
                    rawW &= validW;
                    const Word missed = ~mask;
                    rawW = mask & (rawW | (missed + (rawW & missed)));
                }
                const Word aligned = rawW & mask;
                dst[wi] |= aligned;
                opHits += static_cast<std::size_t>(std::popcount(aligned));
            }
            const double p = std::clamp(static_cast<double>(opHits) / static_cast<double>(wlSamples_[w]), 0.0, 1.0);
            ca.originalLiveTicks[w] += p * opBody;
            ca.maxUnion[w] = std::min(ca.maxUnion[w], std::min(1.0, p + maxDeltaForProb(p)));
        }
    }
    ca.activeBodyTicks = (activeBodyTicksOverride >= 0.0) ? activeBodyTicksOverride : sumBody;
    if (activeBodyTicksOverride >= 0.0 && sumBody > 1e-9) {
        const double scale = activeBodyTicksOverride / sumBody;
        for (std::size_t w = 0; w < numWorkloads_; ++w)
            ca.originalLiveTicks[w] *= scale;
    }
    for (std::size_t w = 0; w < numWorkloads_; ++w) {
        std::size_t h = 0;
        for (std::size_t wi = wlWordBegin_[w]; wi < wlWordEnd_[w]; ++wi)
            h += static_cast<std::size_t>(std::popcount(dst[wi]));
        ca.hits[w] = static_cast<std::uint32_t>(h);
    }
    covers_.push_back(ca);
    return id;
}

ActivityPairStats JointActivityWorkspace::compare(CoverId left, CoverId right, std::size_t workload) const noexcept
{
    ActivityPairStats st;
    if (!valid_ || left >= covers_.size() || right >= covers_.size() || workload >= numWorkloads_)
        return st;
    const std::uint64_t* a = words_.data() + static_cast<std::size_t>(left) * wordsPerRow_;
    const std::uint64_t* b = words_.data() + static_cast<std::size_t>(right) * wordsPerRow_;
    std::uint32_t both = 0;
    for (std::size_t wi = wlWordBegin_[workload]; wi < wlWordEnd_[workload]; ++wi)
        both += static_cast<std::uint32_t>(std::popcount(a[wi] & b[wi]));
    const std::uint32_t cL = covers_[left].hits[workload];
    const std::uint32_t cR = covers_[right].hits[workload];
    st.samples = wlSamples_[workload];
    st.both = both;
    st.onlyLeft = (cL >= both) ? (cL - both) : 0u;
    st.onlyRight = (cR >= both) ? (cR - both) : 0u;
    const std::uint32_t uni = cL + cR - both;
    st.unionProbability = std::clamp(static_cast<double>(uni) / static_cast<double>(st.samples), 0.0, 1.0);
    st.jaccard = (uni > 0) ? (static_cast<double>(both) / static_cast<double>(uni)) : 1.0;
    return st;
}

bool JointActivityWorkspace::respectsUnionCaps(CoverId left, CoverId right) const noexcept
{
    if (!valid_ || left >= covers_.size() || right >= covers_.size())
        return false;
    const auto& L = covers_[left];
    const auto& R = covers_[right];
    if (L.memberCount + R.memberCount > options_.maxMembers)
        return false;
    const double sumBody = L.activeBodyTicks + R.activeBodyTicks;
    for (std::size_t w = 0; w < numWorkloads_; ++w) {
        if (options_.protectColdMembers && ((L.hits[w] == 0) != (R.hits[w] == 0)))
            return false;
        const auto st = compare(left, right, w);
        const double cap = std::min(L.maxUnion[w], R.maxUnion[w]);
        if (st.unionProbability > cap + 1e-9)
            return false;
        const double origLive = L.originalLiveTicks[w] + R.originalLiveTicks[w];
        const double waste = std::max(0.0, st.unionProbability * sumBody - origLive);
        if (origLive > 1e-9 && waste > options_.maxCompanionRatio * origLive + 1e-9)
            return false;
    }
    return true;
}

JointCoverScore JointActivityWorkspace::scoreMerge(CoverId left, CoverId right,
                                                   const JointMergeContext& ctx) const noexcept
{
    JointCoverScore sc;
    if (!valid_ || left >= covers_.size() || right >= covers_.size())
        return sc;
    const auto& L = covers_[left];
    const auto& R = covers_[right];
    sc.respectsCaps = respectsUnionCaps(left, right);

    double wGainSum = 0.0;
    double minGain = std::numeric_limits<double>::infinity();
    for (std::size_t w = 0; w < numWorkloads_; ++w) {
        const auto st = compare(left, right, w);
        const double denom = static_cast<double>(st.samples);
        const double p11 = static_cast<double>(st.both) / denom;
        const double p10 = static_cast<double>(st.onlyLeft) / denom;
        const double p01 = static_cast<double>(st.onlyRight) / denom;

        const double dispSave = ctx.dispatchCheckTicks + p11 * ctx.dispatchEnterTicks;
        const double pubSave = ctx.eliminatedNotifyTicks * std::clamp(ctx.internalEdgeToggleProb[w], 0.0, 1.0);
        const double compPen = p01 * L.activeBodyTicks + p10 * R.activeBodyTicks;
        const double g = dispSave + pubSave + ctx.helperDeltaTicks + ctx.provenReuseTicks -
                         compPen - ctx.footprintPenaltyTicks - ctx.parallelismPenaltyTicks;
        sc.savedDispatch[w] = dispSave;
        sc.savedPublication[w] = pubSave;
        sc.companionPenalty[w] = compPen;
        sc.netGain[w] = g;
        wGainSum += wlWeights_[w] * g;
        minGain = std::min(minGain, g);
    }
    sc.robustGain = wGainSum;
    sc.profitable = sc.respectsCaps &&
                    (!options_.requireEveryWorkload || minGain >= 0.0) &&
                    (wGainSum >= options_.minimumGainTicks);
    return sc;
}

JointActivityWorkspace::CoverId JointActivityWorkspace::merge(CoverId left, CoverId right)
{
    const auto id = static_cast<CoverId>(covers_.size());
    CoverActivity ca;
    ca.id = id;
    words_.resize(words_.size() + wordsPerRow_, 0ULL);
    if (!valid_ || left >= covers_.size() || right >= covers_.size()) {
        covers_.push_back(ca);
        return id;
    }
    const auto& L = covers_[left];
    const auto& R = covers_[right];
    ca.memberCount = L.memberCount + R.memberCount;
    ca.activeBodyTicks = L.activeBodyTicks + R.activeBodyTicks;
    const std::uint64_t* a = words_.data() + static_cast<std::size_t>(left) * wordsPerRow_;
    const std::uint64_t* b = words_.data() + static_cast<std::size_t>(right) * wordsPerRow_;
    std::uint64_t* dst = words_.data() + static_cast<std::size_t>(id) * wordsPerRow_;
    for (std::size_t wi = 0; wi < wordsPerRow_; ++wi)
        dst[wi] = a[wi] | b[wi];
    for (std::size_t w = 0; w < numWorkloads_; ++w) {
        std::size_t h = 0;
        for (std::size_t wi = wlWordBegin_[w]; wi < wlWordEnd_[w]; ++wi)
            h += static_cast<std::size_t>(std::popcount(dst[wi]));
        ca.hits[w] = static_cast<std::uint32_t>(h);
        ca.maxUnion[w] = std::min(L.maxUnion[w], R.maxUnion[w]);
        ca.originalLiveTicks[w] = L.originalLiveTicks[w] + R.originalLiveTicks[w];
    }
    covers_.push_back(ca);
    return id;
}

} // namespace wolvrix::lib::transform::guide
