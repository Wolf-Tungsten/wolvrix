#include "transform/grhsim-guide/model.hpp"

#include "../scalar-logic.hpp"
#include "core/detail/serialization_ids.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-partition/events.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <charconv>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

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

struct SignatureRows {
    static SignatureRows singleWords(std::vector<std::uint64_t> records)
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

    static SignatureRows load(const std::filesystem::path& path, std::size_t expectedKeys, bool allowAbsent)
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

    BitView view(std::uint32_t ordinal) const noexcept
    {
        return {std::span<const std::uint64_t>(words).subspan(offsets[ordinal], wordsPerRow), samples};
    }

    std::size_t samples = 0;
    std::size_t wordsPerRow = 0;
    std::vector<std::size_t> offsets;
    std::vector<std::uint64_t> words;
};

using SizeTable = std::map<std::pair<core::OperationKind, std::size_t>, std::size_t>;

bool parseNumber(std::string_view field, std::size_t& value)
{
    const auto end = field.data() + field.size();
    const auto [ptr, error] = std::from_chars(field.data(), end, value);
    return error == std::errc{} && ptr == end;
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

struct SerializedIndex {
    struct Entry {
        std::uint32_t generation = 0;
        std::uint32_t ordinal = 0;
    };

    template<typename Id>
    void add(std::uint32_t ordinal, Id id)
    {
        if (id.index >= slots.size())
            slots.resize(static_cast<std::size_t>(id.index) + 1);
        slots[id.index] = {id.generation, ordinal};
    }

    template<typename Id>
    std::uint32_t find(core::GraphId graph, Id id) const noexcept
    {
        if (id.graph != graph || id.index >= slots.size() || id.generation != slots[id.index].generation)
            return 0;
        return slots[id.index].ordinal;
    }

    std::vector<Entry> slots;
};

namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

using Word = std::uint64_t;
constexpr auto active = std::numeric_limits<Word>::max();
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

struct WindowWord {
    std::size_t index;
    Word mask;
    bool first;
};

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

template<class Truth>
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

} // namespace

struct Model::Data {
    core::GraphId graph;
    SerializedIndex values;
    SerializedIndex operations;
    SignatureRows changed;
    SignatureRows needed;
    SignatureRows conditions;
    std::filesystem::path profilePrefix;
    std::size_t profileOperations = 0;
    std::vector<Word> predefinedStateChanges;
    std::unordered_map<std::uint32_t, Word> overlappingWrites;
    std::vector<std::size_t> operationSizes;
    SizeTable sizes;
};

struct Model::EventNeeds {
    static constexpr auto unchanged = std::numeric_limits<std::size_t>::max();
    SignatureRows rows;
};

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
    core::detail::forEachSerializedValue(graph, [&](std::uint32_t ordinal, auto id) {
        data->values.add(ordinal, id);
    });
    data->operations.slots.reserve(operationCount + 1);
    data->operationSizes.resize(operationCount + 1, 1);
    core::detail::forEachSerializedOperation(graph, [&](std::uint32_t ordinal, auto id) {
        data->operations.add(ordinal, id);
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
    const auto valueCount = graph.values().size();
    const auto operationCount = graph.operations().size();
    data->values.slots.reserve(valueCount + 1);
    data->operations.slots.reserve(operationCount + 1);
    data->operationSizes.resize(operationCount + 1, 1);
    core::detail::forEachSerializedValue(graph, [&](std::uint32_t ordinal, core::ValueId value) {
        data->values.add(ordinal, value);
    });
    core::detail::forEachSerializedOperation(graph, [&](std::uint32_t ordinal, core::OperationId operation) {
        data->operations.add(ordinal, operation);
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
    const auto chunks = windowWords(data.profilePrefix, phases);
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
    auto& rows = folded->rows;
    rows.samples = phases;
    rows.wordsPerRow = words;
    rows.offsets.resize(data.needed.offsets.size(), Model::EventNeeds::unchanged);
    rows.words.resize(words); // Shared all-zero row.
    std::optional<SignatureRows> recordedStates;
    std::unordered_map<std::uint32_t, std::size_t> profileWriters;
    if (!data.profilePrefix.empty()) {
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
            if (data.profilePrefix.empty()) {
                syntheticChange = data.predefinedStateChanges[state];
                if (!read) {
                    const auto own = predefinedWriteChanges(graph, op, [&](auto v) { return model.tru(v).words[0]; });
                    const auto overlap = data.overlappingWrites.find(state);
                    const auto others = overlap == data.overlappingWrites.end() ? 0 : overlap->second;
                    syntheticChange &= ~own | others;
                }
                stateChanges = {std::span(&syntheticChange, 1), phases};
            } else {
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
    if (!model.data_.unique())
        model.data_ = std::make_shared<Model::Data>(*model.data_);
    auto& data = *model.data_;
    const auto originalOp = data.operations.find(data.graph, original);
    const auto originalValue = data.values.find(data.graph, originalResult);
    data.operations.add(data.needed.offsets.size(), clone);
    data.values.add(data.changed.offsets.size(), cloneResult);
    data.operationSizes.push_back(data.operationSizes[originalOp]);
    data.needed.offsets.push_back(data.needed.offsets[originalOp]);
    data.changed.offsets.push_back(data.changed.offsets[originalValue]);
    data.conditions.offsets.push_back(data.conditions.offsets[originalValue]);
    if (model.eventNeeds_) {
        if (!model.eventNeeds_.unique())
            model.eventNeeds_ = std::make_shared<Model::EventNeeds>(*model.eventNeeds_);
        auto& offsets = model.eventNeeds_->rows.offsets;
        offsets.push_back(offsets[originalOp]);
    }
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
    if (eventNeeds_ && eventNeeds_->rows.offsets[id] != EventNeeds::unchanged)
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

std::string modelSessionKey(const core::Graph& graph)
{
    const auto id = graph.id();
    return "grhsim.guide.model/" + std::to_string(graph.owner().instanceId()) + "/" +
           std::to_string(id.index) + "/" + std::to_string(id.generation);
}

} // namespace wolvrix::lib::transform::guide
