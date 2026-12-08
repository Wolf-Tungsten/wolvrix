#include "transform/grhsim-guide/model.hpp"

#include "core/detail/serialization_ids.hpp"
#include "transform/grhsim-guide/size.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <charconv>
#include <fstream>
#include <limits>
#include <map>
#include <stdexcept>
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

} // namespace

struct Model::Data {
    core::GraphId graph;
    SerializedIndex values;
    SerializedIndex operations;
    SignatureRows changed;
    SignatureRows needed;
    SignatureRows conditions;
    std::vector<std::size_t> operationSizes;
    SizeTable sizes;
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
    return data_ ? data_->needed.view(data_->operations.find(data_->graph, operation)) : BitView{};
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
