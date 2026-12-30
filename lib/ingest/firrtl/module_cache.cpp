#include "incremental.hpp"

#include <cstring>
#include <fstream>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>

namespace wolvrix::lib::ingest::detail {
namespace {

class Writer {
public:
    std::string bytes;

    template<typename Scalar>
    void scalar(Scalar value) {
        static_assert(std::is_arithmetic_v<Scalar>);
        bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
    }

    void count(std::size_t size) {
        if (size > UINT32_MAX) throw std::length_error("FIRRTL cache record too large");
        while (size >= 128) {
            bytes.push_back(static_cast<char>((size & 127) | 128));
            size >>= 7;
        }
        bytes.push_back(static_cast<char>(size));
    }

    void text(std::string_view value) {
        const auto found = strings_.find(value);
        if (found != strings_.end()) {
            count(found->second);
            return;
        }
        count(strings_.size());
        strings_.emplace(value, strings_.size());
        count(value.size());
        bytes.append(value);
    }

    void location(const std::optional<core::SrcLoc>& loc) {
        scalar<uint8_t>(loc.has_value());
        if (!loc) return;
        text(loc->file);
        scalar(loc->line);
        count(loc->column);
        count(loc->endLine);
        count(loc->endColumn);
        text(loc->origin);
        text(loc->pass);
        text(loc->note);
    }

    void attribute(std::string_view key, const core::AttributeValue& value) {
        text(key);
        scalar<uint8_t>(value.index());
        std::visit([&](const auto& payload) { field(payload); }, value);
    }

private:
    struct Hash {
        using is_transparent = void;
        std::size_t operator()(std::string_view value) const noexcept {
            return std::hash<std::string_view>{}(value);
        }
    };
    std::unordered_map<std::string, std::size_t, Hash, std::equal_to<>> strings_;

    void field(const std::string& value) { text(value); }
    void field(bool value) { scalar<uint8_t>(value); }
    void field(int64_t value) { scalar(value); }
    void field(double value) { scalar(value); }
    template<typename Element>
    void field(const std::vector<Element>& values) {
        count(values.size());
        for (const auto& value : values) field(value);
    }
};

class Reader {
public:
    explicit Reader(std::string_view bytes) : bytes_(bytes) {}

    int64_t lineDelta = 0;

    bool empty() const { return bytes_.empty(); }

    template<typename Scalar>
    Scalar scalar() {
        static_assert(std::is_arithmetic_v<Scalar>);
        Scalar value;
        if (bytes_.size() < sizeof(value)) throw std::invalid_argument("truncated FIRRTL cache record");
        std::memcpy(&value, bytes_.data(), sizeof(value));
        bytes_.remove_prefix(sizeof(value));
        return value;
    }

    uint32_t number() {
        uint32_t result = 0;
        for (unsigned shift = 0; shift <= 28; shift += 7) {
            const auto byte = scalar<uint8_t>();
            if (shift == 28 && byte > 15) break;
            result |= uint32_t(byte & 127) << shift;
            if (byte < 128) return result;
        }
        throw std::invalid_argument("invalid FIRRTL cache integer");
    }

    uint32_t count() {
        const auto size = number();
        if (size > bytes_.size()) throw std::invalid_argument("invalid FIRRTL cache record length");
        return size;
    }

    std::string_view text() {
        const auto slot = number();
        if (slot == strings_.size()) {
            const auto length = count();
            strings_.push_back(bytes_.substr(0, length));
            bytes_.remove_prefix(length);
        }
        return strings_.at(slot);
    }

    std::optional<core::SrcLocView> location() {
        if (!scalar<uint8_t>()) return std::nullopt;
        core::SrcLocView loc;
        loc.file = text();
        loc.line = scalar<uint32_t>();
        loc.column = number();
        loc.endLine = number();
        loc.endColumn = number();
        if (loc.line) loc.line += lineDelta;
        if (loc.endLine) loc.endLine += lineDelta;
        loc.origin = text();
        loc.pass = text();
        loc.note = text();
        return loc;
    }

    template<typename Element>
    std::vector<Element> array() {
        std::vector<Element> result;
        for (auto left = count(); left; --left) {
            if constexpr (std::is_same_v<Element, std::string>) result.emplace_back(text());
            else if constexpr (std::is_same_v<Element, bool>) result.push_back(scalar<uint8_t>() != 0);
            else result.push_back(scalar<Element>());
        }
        return result;
    }

    core::AttributeValue attribute() {
        static_assert(std::variant_size_v<core::AttributeValue> == 8);
        switch (scalar<uint8_t>()) {
        case 0: return scalar<uint8_t>() != 0;
        case 1: return scalar<int64_t>();
        case 2: return scalar<double>();
        case 3: return std::string(text());
        case 4: return array<bool>();
        case 5: return array<int64_t>();
        case 6: return array<double>();
        case 7: return array<std::string>();
        default: throw std::invalid_argument("invalid FIRRTL cache attribute");
        }
    }

private:
    std::string_view bytes_;
    std::vector<std::string_view> strings_;
};

constexpr std::string_view magic = "GRHPACK1";
constexpr uint64_t headerSize = magic.size() + sizeof(uint64_t);

// The launcher checks the full file against the snapshot's SHA-256.
// These checks guard individual slices and never replace exact key comparison.
uint64_t checksum(std::string_view bytes) {
    uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char byte : bytes) hash = (hash ^ byte) * 1099511628211ULL;
    return hash;
}
}

void ModulePack::open(const std::filesystem::path& path, std::size_t slots) {
    static_assert(sizeof(Entry) == 4 * sizeof(uint64_t));
    records_.resize(slots);
    const auto bytes = input_.emplace(path).bytes();
    if (bytes.size() < headerSize || !bytes.starts_with(magic)) return;
    uint64_t count;
    std::memcpy(&count, bytes.data() + magic.size(), sizeof(count));
    if (!count || count > (bytes.size() - headerSize) / sizeof(Entry)) return;
    std::vector<Entry> entries(count);
    std::memcpy(entries.data(), bytes.data() + headerSize, count * sizeof(Entry));
    uint64_t offset = headerSize + count * sizeof(Entry);
    for (const auto& entry : entries) {
        if (entry.offset != offset || entry.length > bytes.size() - offset) return;
        offset += entry.length;
    }
    if (offset == bytes.size()) directory_ = std::move(entries);
}

void ModulePack::save(const std::filesystem::path& path) {
    const uint64_t count = records_.size();
    uint64_t offset = headerSize + count * sizeof(Entry);
    std::vector<Entry> entries;
    entries.reserve(count);
    for (auto& record : records_) {
        record.entry.offset = offset;
        offset += record.entry.length;
        entries.push_back(record.entry);
    }
    if (offset == headerSize + count * sizeof(Entry)) return;
    std::ofstream file;
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.open(path, std::ios::binary);
    file.write(magic.data(), magic.size());
    file.write(reinterpret_cast<const char*>(&count), sizeof(count));
    file.write(reinterpret_cast<const char*>(entries.data()), count * sizeof(Entry));
    for (const auto& record : records_) {
        const auto bytes = record.borrowed.empty() ? std::string_view(record.encoded) : record.borrowed;
        if (!bytes.empty()) file.write(bytes.data(), bytes.size());
    }
    file.close();
}

void ModulePack::store(std::size_t slot, std::string_view context, uint64_t line, const core::Graph& graph,
                       const std::vector<SourcePosition>& covers) {
    if (graph.semanticTree() || !graph.inoutPorts().empty() || !graph.generateGroups().empty()) return;
    Writer output;
    output.text("GRH3");
    output.text(context);
    output.scalar(line);
    output.text(graph.symbol());
    output.count(covers.size());
    for (const auto& position : covers) {
        output.scalar(position.line - line);
        output.scalar(position.column);
        output.text(position.sourceLine);
        output.text(position.sourceInfo);
    }
    output.scalar<uint8_t>(graph.localCyclesChecked());
    output.count(graph.metadata().size());
    for (const auto& entry : graph.metadata()) output.attribute(entry.key, entry.value);
    const auto symbol = [&](core::SymbolId name) {
        output.text(name.valid() ? graph.symbolText(name) : std::string_view{});
    };
    const auto values = graph.values();
    output.count(values.size());
    uint32_t ordinal = 0;
    for (const auto value : values) {
        if (value.index != ++ordinal || value.generation || !graph.valueSemanticIds(value).empty()) return;
        symbol(graph.valueSymbol(value));
        output.scalar<uint8_t>(static_cast<uint8_t>(graph.valueType(value)));
        output.scalar(graph.valueWidth(value));
        output.scalar<uint8_t>(graph.valueSigned(value));
        output.scalar<uint8_t>(static_cast<uint8_t>(graph.valueDomain(value)));
        const auto shape = graph.valueShape(value);
        output.count(shape.size());
        for (const auto extent : shape) output.scalar(extent);
        output.location(graph.valueSrcLoc(value));
    }
    const auto operations = graph.operations();
    output.count(operations.size());
    ordinal = 0;
    for (const auto operation : operations) {
        if (operation.index != ++ordinal || operation.generation || !graph.opSemanticIds(operation).empty()) return;
        symbol(graph.operationSymbol(operation));
        output.text(core::toString(graph.opKind(operation)));
        const auto attributes = graph.opAttrRange(operation);
        output.count(attributes.size());
        for (const auto attr : attributes) output.attribute(attr.key(), attr.value().toOwned());
        for (const auto edges : {graph.opOperands(operation), graph.opResults(operation)}) {
            output.count(edges.size());
            for (const auto edge : edges) output.count(edge.index);
        }
        output.location(graph.opSrcLoc(operation));
    }
    for (const auto ports : {graph.inputPorts(), graph.outputPorts()}) {
        output.count(ports.size());
        for (const auto& port : ports) {
            output.text(port.name);
            output.count(port.value.index);
        }
    }
    output.count(graph.declaredSymbols().size());
    for (const auto name : graph.declaredSymbols()) symbol(name);
    auto& record = records_.at(slot);
    record.entry = {0, output.bytes.size(), checksum(context), checksum(output.bytes)};
    record.encoded = std::move(output.bytes);
}

bool ModulePack::restore(std::size_t slot, std::size_t previous, std::string_view context, uint64_t line,
                         core::Graph& graph, std::vector<SourcePosition>& covers, const firrtl::Source& source) {
    if (previous >= directory_.size()) return false;
    const auto& entry = directory_[previous];
    if (!entry.length || entry.context != checksum(context)) return false;
    const auto bytes = input_->bytes().substr(entry.offset, entry.length);
    if (checksum(bytes) != entry.checksum) return false;
    Reader input(bytes);
    if (input.text() != "GRH3" || input.text() != context) return false;
    input.lineDelta = static_cast<int64_t>(line) - static_cast<int64_t>(input.scalar<uint64_t>());
    if (input.text() != graph.symbol()) return false;
    for (auto left = input.count(); left; --left) {
        SourcePosition position;
        position.unit = source.unit();
        position.file = source.path();
        position.line = line + input.scalar<uint64_t>();
        position.column = input.scalar<uint64_t>();
        position.sourceLine = input.text();
        position.sourceInfo = input.text();
        covers.push_back(std::move(position));
    }
    const bool checked = input.scalar<uint8_t>() != 0;
    for (auto left = input.count(); left; --left) {
        const auto key = input.text();
        graph.setMetadata(key, input.attribute());
    }
    std::vector<core::ValueId> values{core::ValueId::invalid()};
    const auto valueCount = input.count();
    graph.reserveValueCapacity(valueCount);
    for (uint32_t index = 0; index < valueCount; ++index) {
        const auto name = input.text();
        core::LogicalType type;
        type.kind = static_cast<core::ValueType>(input.scalar<uint8_t>());
        type.width = input.scalar<int32_t>();
        type.isSigned = input.scalar<uint8_t>() != 0;
        type.domain = static_cast<core::LogicDomain>(input.scalar<uint8_t>());
        type.shape = input.array<int64_t>();
        const auto value = name.empty() ? graph.createTemporaryValue(type) : graph.createValue(graph.internSymbol(name), type);
        if (auto location = input.location()) graph.setValueSrcLocView(value, *location);
        values.push_back(value);
    }
    const auto valueRef = [&] { return values.at(input.number()); };
    const auto operationCount = input.count();
    graph.reserveOperationCapacity(operationCount);
    for (uint32_t index = 0; index < operationCount; ++index) {
        const auto name = input.text();
        const auto kind = core::parseOperationKind(input.text()).value();
        const auto operation = name.empty() ? graph.createTemporaryOperation(kind) : graph.createOperation(kind, graph.internSymbol(name));
        for (auto left = input.count(); left; --left) {
            const auto key = input.text();
            auto value = input.attribute();
            if (key == "firrtl.line") std::get<int64_t>(value) += input.lineDelta;
            graph.setAttr(operation, key, std::move(value));
        }
        for (auto left = input.count(); left; --left) graph.addOperand(operation, valueRef());
        for (auto left = input.count(); left; --left) graph.addResult(operation, valueRef());
        if (auto location = input.location()) graph.setOpSrcLocView(operation, *location);
    }
    const auto ports = [&] {
        std::vector<core::Port> entries;
        const auto count = input.count();
        entries.reserve(count);
        for (uint32_t index = 0; index < count; ++index)
            entries.push_back({std::string(input.text()), valueRef()});
        return entries;
    };
    graph.bindInputPorts(ports());
    graph.bindOutputPorts(ports());
    for (auto left = input.count(); left; --left) graph.addDeclaredSymbol(graph.internSymbol(input.text()));
    if (!input.empty()) throw std::invalid_argument("trailing FIRRTL cache data");
    if (checked) graph.markLocalCyclesChecked();
    auto& record = records_.at(slot);
    record.entry = entry;
    record.borrowed = bytes;
    return true;
}

}
