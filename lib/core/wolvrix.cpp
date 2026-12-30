#include "core/generation_options.hpp"
#include "core/wolvrix.hpp"
#include "core/detail/attribute_keys.hpp"
#include "core/detail/block_executor.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/detail/graph_profile.hpp"
#include "core/detail/json_attributes.hpp"
#include "core/op_definition.hpp"
#include "slang/util/SmallVector.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <mutex>
#include <numeric>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>

#include "slang/text/Json.h"

namespace wolvrix::lib::core
{
    namespace detail {
        namespace {
            constexpr std::size_t firrtlSourceLimit = 8;
            constexpr std::size_t firrtlSourceFields = 5;

            auto sourceOrder(const FirrtlSource& source) {
                return std::tie(source.file, source.line, source.instance, source.module, source.scala);
            }

            FirrtlProvenance sourceLocation(const std::optional<SrcLoc>& location,
                                             std::string_view module, std::string_view instance) {
                FirrtlProvenance result;
                if (location && location->pass == "ingest-firrtl" && location->line != 0) {
                    result.sources.push_back({location->file, std::string(module), std::string(instance),
                                              location->line, location->note});
                }
                return result;
            }
        }

        bool firrtlProvenanceEnabled() {
            const auto* setting = core::generationOption("track-provenance");
            return setting && std::string_view(setting) == "1";
        }

        FirrtlProvenance firrtlProvenance(const Graph& graph, OperationId operation) {
            if (!operation) return {};
            const auto attrs = graph.opAttrRange(operation);
            FirrtlProvenance result;
            if (const auto attr = attrs.find(firrtlProvenanceKey)) {
                const auto values = attr->value().asStringList();
                if (values.size() % firrtlSourceFields)
                    throw std::invalid_argument("Malformed FIRRTL provenance");
                result.sources.reserve(values.size() / firrtlSourceFields);
                for (std::size_t i = 0; i < values.size(); i += firrtlSourceFields) {
                    uint32_t line = 0;
                    const std::string_view field = values[i + 3];
                    const auto parsed = std::from_chars(field.data(), field.data() + field.size(), line);
                    if (parsed.ec != std::errc{} || parsed.ptr != field.data() + field.size())
                        throw std::invalid_argument("Malformed FIRRTL provenance line");
                    result.sources.push_back({std::string(values[i]), std::string(values[i + 1]),
                        std::string(values[i + 2]), line, std::string(values[i + 4])});
                }
            } else if (const auto instance = attrs.find(firrtlInstanceKey)) {
                const auto location = graph.opSrcLoc(operation);
                const auto path = instance->value().asString();
                const auto separator = path.find('\n');
                if (separator == std::string_view::npos)
                    throw std::invalid_argument("Malformed FIRRTL provenance instance");
                result = sourceLocation(location, path.substr(0, separator), path.substr(separator + 1));
            } else {
                result = sourceLocation(graph.opSrcLoc(operation), graph.symbol(), graph.symbol());
            }
            if (const auto attr = attrs.find(firrtlTruncationKey))
                result.truncated = static_cast<uint64_t>(attr->value().asInt());
            if (const auto attr = attrs.find(firrtlSyntheticKey))
                result.synthetic = attr->value().asBool();
            return result;
        }

        FirrtlProvenance firrtlValueProvenance(const Graph& graph, ValueId value, std::string_view instance) {
            if (!value) return {};
            auto result = firrtlProvenance(graph, graph.valueDef(value));
            if (result.sources.empty())
                result = sourceLocation(graph.valueSrcLoc(value), graph.symbol(), graph.symbol());
            if (!instance.empty())
                for (auto& source : result.sources) source.instance = instance;
            return result;
        }

        void mergeFirrtlProvenance(FirrtlProvenance& target, const FirrtlProvenance& source) {
            target.sources.insert(target.sources.end(), source.sources.begin(), source.sources.end());
            std::ranges::sort(target.sources, {}, sourceOrder);
            const auto duplicates = std::ranges::unique(target.sources);
            target.sources.erase(duplicates.begin(), duplicates.end());
            target.truncated += source.truncated;
            if (target.sources.size() > firrtlSourceLimit) {
                target.truncated += target.sources.size() - firrtlSourceLimit;
                target.sources.resize(firrtlSourceLimit);
            }
        }

        void addFirrtlProvenance(Graph& graph, OperationId op, const FirrtlProvenance& source, bool synthetic) {
            if (!firrtlProvenanceEnabled() || !op) return;
            if (source.sources.empty() && !source.truncated && !synthetic) return;
            auto target = firrtlProvenance(graph, op);
            mergeFirrtlProvenance(target, source);
            if (!target.sources.empty()) {
                std::vector<std::string> entries;
                entries.reserve(target.sources.size() * firrtlSourceFields);
                for (auto& entry : target.sources) {
                    entries.push_back(std::move(entry.file));
                    entries.push_back(std::move(entry.module));
                    entries.push_back(std::move(entry.instance));
                    entries.push_back(std::to_string(entry.line));
                    entries.push_back(std::move(entry.scala));
                }
                graph.setAttr(op, firrtlProvenanceKey, std::move(entries));
                graph.eraseAttr(op, firrtlInstanceKey);
            }
            if (target.truncated)
                graph.setAttr(op, firrtlTruncationKey, static_cast<int64_t>(target.truncated));
            if (synthetic)
                graph.setAttr(op, firrtlSyntheticKey, true);
        }

        void mergeFirrtlProvenance(Graph& target, OperationId op, const Graph& source,
                                  OperationId sourceOp, std::string_view instance, bool synthetic) {
            if (!firrtlProvenanceEnabled() || !op || (op == sourceOp && &target == &source)) return;
            auto provenance = firrtlProvenance(source, sourceOp);
            if (!instance.empty())
                for (auto& entry : provenance.sources)
                    if (entry.instance == source.symbol()) entry.instance = instance;
            addFirrtlProvenance(target, op, provenance, synthetic);
        }

        void copyFirrtlProvenance(Graph& target, OperationId op, const Graph& source, OperationId sourceOp) {
            if (!firrtlProvenanceEnabled() || (op == sourceOp && &target == &source)) return;
            for (const auto key : {firrtlProvenanceKey, firrtlTruncationKey, firrtlSyntheticKey, firrtlInstanceKey}) {
                const auto attribute = source.opAttrRange(sourceOp).find(key);
                const auto existing = target.opAttrRange(op).find(key);
                if (attribute && (!existing || !(attribute->value() == existing->value())))
                    target.setAttrView(op, key, attribute->value());
                else if (!attribute && existing)
                    target.eraseAttr(op, key);
            }
        }

        void setFirrtlInstance(Graph& graph, OperationId op, std::string_view module, std::string_view instance) {
            if (module == instance) return;
            auto name = std::string(module);
            name += '\n';
            name += instance;
            graph.setAttr(op, firrtlInstanceKey, std::move(name));
        }

        void relocateFirrtlInstance(Graph& graph, OperationId op, std::string_view module, std::string_view instance) {
            auto provenance = firrtlProvenance(graph, op);
            for (auto& source : provenance.sources)
                if (source.instance == module) source.instance = instance;
            std::ranges::sort(provenance.sources, {}, sourceOrder);
            graph.eraseAttr(op, firrtlProvenanceKey);
            graph.eraseAttr(op, firrtlTruncationKey);
            addFirrtlProvenance(graph, op, provenance);
        }

        void markFirrtlSynthetic(Graph& graph, OperationId operation, std::span<const ValueId> servedValues) {
            if (!firrtlProvenanceEnabled()) return;
            FirrtlProvenance provenance;
            for (const auto value : servedValues)
                mergeFirrtlProvenance(provenance, firrtlValueProvenance(graph, value));
            addFirrtlProvenance(graph, operation, provenance, true);
        }

        FirrtlCoverage firrtlCoverage(const Graph& graph) {
            FirrtlCoverage result;
            for (const auto operation : graph.operations()) {
                ++result.operations;
                const auto attrs = graph.opAttrRange(operation);
                const auto synthetic = attrs.find(firrtlSyntheticKey);
                const auto discarded = attrs.find(firrtlTruncationKey);
                const auto provenance = attrs.find(firrtlProvenanceKey);
                if (synthetic && synthetic->value().asBool()) {
                    ++result.synthetic;
                } else if (provenance && !provenance->value().asStringList().empty()) {
                    ++result.sourced;
                } else if (const auto loc = graph.opSrcLoc(operation); loc && loc->pass == "ingest-firrtl" && loc->line) {
                    ++result.sourced;
                } else {
                    ++result.missing;
                }
                if (discarded) result.truncated += static_cast<uint64_t>(discarded->value().asInt());
            }
            return result;
        }
    } // namespace detail

    namespace {
        constexpr uint32_t SharedAttributeKey = 0x80000000;

        detail::StringPool& sharedAttributeKeys()
        {
            static detail::StringPool keys;
            return keys;
        }

        constexpr std::size_t InvalidBoundarySlot = std::numeric_limits<std::size_t>::max();

        template <typename Index, typename Key>
        void appendIndexedRow(Index& index, std::vector<std::size_t>& slots,
                              const Key& key, std::size_t row)
        {
            if (slots.size() <= row) slots.resize(row + 1, InvalidBoundarySlot);
            auto& rows = index[key];
            slots[row] = rows.size();
            rows.push_back(row);
        }

        template <typename Rows, typename Key>
        void appendIndexedRow(std::vector<Rows>& index, std::vector<std::size_t>& slots,
                              const Key& key, std::size_t row)
        {
            if (slots.size() <= row) slots.resize(row + 1, InvalidBoundarySlot);
            if (index.size() <= key) index.resize(static_cast<std::size_t>(key) + 1);
            auto& rows = index[key];
            slots[row] = rows.size();
            rows.push_back(row);
        }

        template <typename Index, typename Key>
        void eraseIndexedRow(Index& index, std::vector<std::size_t>& slots,
                             const Key& key, std::size_t row)
        {
            if (row >= slots.size() || slots[row] == InvalidBoundarySlot) return;
            const auto found = index.find(key);
            if (found == index.end()) throw std::logic_error("missing Semantic boundary index bucket");
            auto& rows = found->second;
            const auto slot = slots[row];
            if (slot >= rows.size() || rows[slot] != row)
                throw std::logic_error("stale Semantic boundary index slot");
            const auto moved = rows.back();
            rows[slot] = moved;
            slots[moved] = slot;
            rows.pop_back();
            slots[row] = InvalidBoundarySlot;
            if (rows.empty()) index.erase(found);
        }

        template <typename Rows, typename Key>
        void eraseIndexedRow(std::vector<Rows>& index, std::vector<std::size_t>& slots,
                             const Key& key, std::size_t row)
        {
            if (row >= slots.size() || slots[row] == InvalidBoundarySlot) return;
            if (key >= index.size()) throw std::logic_error("missing Semantic boundary index bucket");
            auto& rows = index[key];
            const auto slot = slots[row];
            if (slot >= rows.size() || rows[slot] != row)
                throw std::logic_error("stale Semantic boundary index slot");
            const auto moved = rows.back();
            rows[slot] = moved;
            slots[moved] = slot;
            rows.pop_back();
            slots[row] = InvalidBoundarySlot;
        }

        template <typename Function>
        void fillBlockRows(std::size_t count, std::size_t threads, Function&& fill) {
            // Preparation reserves all vectors and imports payload IDs. Workers
            // only write disjoint scalar rows, with no allocation or graph API.
            threads = std::min(threads, count / 16384);
            if (threads < 2) {
                fill(0, count);
                return;
            }
            std::vector<std::jthread> workers;
            workers.reserve(threads - 1);
            for (std::size_t worker = 1; worker < threads; ++worker) {
                const std::size_t begin = count * worker / threads;
                const std::size_t end = count * (worker + 1) / threads;
                workers.emplace_back([&, begin, end] { fill(begin, end); });
            }
            fill(0, count / threads);
        }

        struct ProfileCounters {
            std::atomic<uint64_t> symbolInserts{0};
            std::atomic<uint64_t> attributeWrites{0};
            std::atomic<uint64_t> attributeBytes{0};
            std::atomic<uint64_t> srcLocWrites{0};
            std::atomic<uint64_t> srcLocBytes{0};
            std::atomic<uint64_t> valueAllocations{0};
            std::atomic<uint64_t> operationAllocations{0};
            std::atomic<uint64_t> freezeCount{0};
            std::atomic<uint64_t> thawCount{0};
            std::atomic<bool> enabled{[] {
                const char *env = std::getenv("WOLVRIX_GRH_PROFILE");
                return env && std::string_view(env) == "1";
            }()};
        };

        ProfileCounters profileCounters;

        uint64_t srcLocBytes(const SrcLocView& loc) noexcept {
            return static_cast<uint64_t>(loc.file.size() + loc.origin.size() +
                                         loc.pass.size() + loc.note.size());
        }

        uint64_t attributePayloadBytes(const AttributeValue& value) noexcept {
            return std::visit([](const auto& item) -> uint64_t {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<T, std::string>) return item.size();
                else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
                    uint64_t bytes = 0; for (const auto& text : item) bytes += text.size(); return bytes;
                } else if constexpr (std::is_same_v<T, std::vector<bool>>) return (item.size() + 7) / 8;
                else if constexpr (std::is_same_v<T, std::vector<int64_t>>) return item.size() * sizeof(int64_t);
                else if constexpr (std::is_same_v<T, std::vector<double>>) return item.size() * sizeof(double);
                else return sizeof(T);
            }, value);
        }
    }

    bool detail::graphProfileEnabled() noexcept { return profileCounters.enabled.load(std::memory_order_relaxed); }
    void detail::setGraphProfileEnabled(bool enabled) noexcept { profileCounters.enabled.store(enabled, std::memory_order_relaxed); }
    void detail::resetGraphProfileStats() noexcept {
        profileCounters.symbolInserts.store(0, std::memory_order_relaxed);
        profileCounters.attributeWrites.store(0, std::memory_order_relaxed);
        profileCounters.attributeBytes.store(0, std::memory_order_relaxed);
        profileCounters.srcLocWrites.store(0, std::memory_order_relaxed);
        profileCounters.srcLocBytes.store(0, std::memory_order_relaxed);
        profileCounters.valueAllocations.store(0, std::memory_order_relaxed);
        profileCounters.operationAllocations.store(0, std::memory_order_relaxed);
        profileCounters.freezeCount.store(0, std::memory_order_relaxed);
        profileCounters.thawCount.store(0, std::memory_order_relaxed);
    }
    detail::GraphProfileStats detail::graphProfileStats() noexcept {
        return {
            profileCounters.symbolInserts.load(std::memory_order_relaxed),
            profileCounters.attributeWrites.load(std::memory_order_relaxed),
            profileCounters.attributeBytes.load(std::memory_order_relaxed),
            profileCounters.srcLocWrites.load(std::memory_order_relaxed),
            profileCounters.srcLocBytes.load(std::memory_order_relaxed),
            profileCounters.valueAllocations.load(std::memory_order_relaxed),
            profileCounters.operationAllocations.load(std::memory_order_relaxed),
            profileCounters.freezeCount.load(std::memory_order_relaxed),
            profileCounters.thawCount.load(std::memory_order_relaxed)};
    }

    bool detail::attributeValueIsJsonSerializable(const AttributeValue &value)
    {
        struct Visitor
        {
            bool operator()(bool) const noexcept { return true; }
            bool operator()(int64_t) const noexcept { return true; }
            bool operator()(double v) const noexcept { return std::isfinite(v); }
            bool operator()(const std::string &) const noexcept { return true; }
            bool operator()(const std::vector<bool> &) const noexcept { return true; }
            bool operator()(const std::vector<int64_t> &) const noexcept { return true; }
            bool operator()(const std::vector<double> &arr) const noexcept
            {
                for (double entry : arr)
                {
                    if (!std::isfinite(entry))
                    {
                        return false;
                    }
                }
                return true;
            }
            bool operator()(const std::vector<std::string> &) const noexcept { return true; }
        };

        return std::visit(Visitor{}, value);
    }

    AttrValueKind AttrValueView::kind() const
    {
        if (payload_) return payload_->attribute(record_).kind;
        if (!value_) throw std::logic_error("invalid attribute value view");
        return static_cast<AttrValueKind>(value_->index());
    }

    bool AttrValueView::asBool() const
    {
        if (kind() != AttrValueKind::Bool) throw std::logic_error("attribute value is not bool");
        return payload_ ? payload_->attribute(record_).payload != 0 : std::get<bool>(*value_);
    }

    int64_t AttrValueView::asInt() const
    {
        if (kind() != AttrValueKind::Int) throw std::logic_error("attribute value is not int64");
        if (!payload_) return std::get<int64_t>(*value_);
        const uint64_t bits = payload_->attribute(record_).payload;
        int64_t result;
        std::memcpy(&result, &bits, sizeof(result));
        return result;
    }

    double AttrValueView::asDouble() const
    {
        if (kind() != AttrValueKind::Double) throw std::logic_error("attribute value is not double");
        if (!payload_) return std::get<double>(*value_);
        const uint64_t bits = payload_->attribute(record_).payload;
        double result;
        std::memcpy(&result, &bits, sizeof(result));
        return result;
    }

    std::string_view AttrValueView::asString() const
    {
        if (kind() != AttrValueKind::String) throw std::logic_error("attribute value is not string");
        return payload_ ? payload_->string(static_cast<uint32_t>(payload_->attribute(record_).payload))
                        : std::string_view(std::get<std::string>(*value_));
    }

    BoolListView AttrValueView::asBoolList() const
    {
        if (kind() != AttrValueKind::BoolList) throw std::logic_error("attribute value is not bool list");
        if (!payload_) return BoolListView(std::get<std::vector<bool>>(*value_));
        const auto record = payload_->attribute(record_);
        return {payload_->bitPayload(record.slice), record.slice.count};
    }

    std::span<const int64_t> AttrValueView::asIntList() const
    {
        if (kind() != AttrValueKind::IntList) throw std::logic_error("attribute value is not int list");
        return payload_ ? payload_->int64Payload(payload_->attribute(record_).slice)
                        : std::span<const int64_t>(std::get<std::vector<int64_t>>(*value_));
    }

    std::span<const double> AttrValueView::asDoubleList() const
    {
        if (kind() != AttrValueKind::DoubleList) throw std::logic_error("attribute value is not double list");
        return payload_ ? payload_->doublePayload(payload_->attribute(record_).slice)
                        : std::span<const double>(std::get<std::vector<double>>(*value_));
    }

    StringListView AttrValueView::asStringList() const
    {
        if (kind() != AttrValueKind::StringList) throw std::logic_error("attribute value is not string list");
        return payload_ ? StringListView(payload_, payload_->stringListPayload(payload_->attribute(record_).slice))
                        : StringListView(std::get<std::vector<std::string>>(*value_));
    }

    AttributeValue AttrValueView::toOwned() const
    {
        if (!payload_) {
            if (!value_) throw std::logic_error("invalid attribute value view");
            return *value_;
        }
        switch (kind()) {
        case AttrValueKind::Bool: return asBool();
        case AttrValueKind::Int: return asInt();
        case AttrValueKind::Double: return asDouble();
        case AttrValueKind::String: return std::string(asString());
        case AttrValueKind::BoolList: { const auto values = asBoolList(); return std::vector<bool>(values.begin(), values.end()); }
        case AttrValueKind::IntList: { const auto values = asIntList(); return std::vector<int64_t>(values.begin(), values.end()); }
        case AttrValueKind::DoubleList: { const auto values = asDoubleList(); return std::vector<double>(values.begin(), values.end()); }
        case AttrValueKind::StringList: { const auto values = asStringList(); return std::vector<std::string>(values.begin(), values.end()); }
        }
        throw std::logic_error("unknown attribute value alternative");
    }

    std::string_view StringListView::operator[](std::size_t index) const
    {
        return payload_ ? payload_->string(ids_[index]) : std::string_view(legacy_[index]);
    }

    bool operator==(AttrValueView left, AttrValueView right)
    {
        if (!left.valid() || !right.valid()) return left.valid() == right.valid();
        if (left.kind() != right.kind()) return false;
        const auto equal = [](const auto& a, const auto& b) {
            return std::equal(a.begin(), a.end(), b.begin(), b.end());
        };
        switch (left.kind()) {
        case AttrValueKind::Bool: return left.asBool() == right.asBool();
        case AttrValueKind::Int: return left.asInt() == right.asInt();
        case AttrValueKind::Double: return left.asDouble() == right.asDouble();
        case AttrValueKind::String: return left.asString() == right.asString();
        case AttrValueKind::BoolList: return equal(left.asBoolList(), right.asBoolList());
        case AttrValueKind::IntList: return equal(left.asIntList(), right.asIntList());
        case AttrValueKind::DoubleList: return equal(left.asDoubleList(), right.asDoubleList());
        case AttrValueKind::StringList: return equal(left.asStringList(), right.asStringList());
        }
        return false;
    }

    std::string_view GraphPayload::attributeKey(RecordId id) const
    {
        if (id == 0 || id >= attrKeys_.size()) throw std::out_of_range("GraphStore attribute id");
        return string(attrKeys_[id]);
    }

    AttrRef AttrRange::const_iterator::operator*() const
    {
        if (!payload_) return AttrRef(attrs_[index_].key, &attrs_[index_].value);
        const uint32_t id = records_[index_];
        return AttrRef(payload_->attributeKey(id), AttrValueView(payload_, id));
    }

    std::optional<AttrRef> AttrRange::find(std::string_view key) const noexcept
    {
        // Search the key column without touching tags or variable-length payloads.
        if (payload_) {
            for (const auto id : records_) {
                const auto name = payload_->attributeKey(id);
                if (name == key) return AttrRef(name, AttrValueView(payload_, id));
            }
        } else {
            for (const auto& attr : attrs_)
                if (attr.key == key) return AttrRef(attr.key, &attr.value);
        }
        return std::nullopt;
    }

    GraphPayload::GraphPayload(std::shared_ptr<detail::StringPool> strings)
        : stringPool_(strings ? std::move(strings) : std::make_shared<detail::StringPool>())
    {
        // ID zero is the null payload reference.  Keeping it in every pool
        // makes malformed/optional records cheap to inspect and preserves
        // stable one-based record IDs across compact().
        attrKeys_.push_back(0);
        attrTags_.push_back(AttrValueKind::Bool);
        attrPayloads_.push_back(0);
        srcLocs_.push_back({});
    }

    GraphPayload::StringId GraphPayload::internString(std::string_view text)
    {
        return stringPool_->intern(text);
    }

    void detail::registerAttributeKeys(std::span<const std::string_view> keys)
    {
        auto& pool = sharedAttributeKeys();
        for (const auto key : keys) pool.intern(key);
    }

    GraphPayload::StringId GraphPayload::internAttrKey(std::string_view text)
    {
        if (const auto id = sharedAttributeKeys().lookup(text))
            return SharedAttributeKey | id;
        return internString(text);
    }

    std::string_view GraphPayload::string(StringId id) const noexcept
    {
        if (id & SharedAttributeKey)
            return sharedAttributeKeys().text(id & ~SharedAttributeKey);
        return stringPool_->text(id);
    }

    GraphPayload::RecordId GraphPayload::internAttribute(std::string_view key, const AttributeValue& value)
    {
        return internAttribute(key, AttrValueView(&value));
    }

    GraphPayload::RecordId GraphPayload::internAttribute(std::string_view key, AttrValueView value)
    {
        if (value.payload_ == this) {
            const auto record = attribute(value.record_);
            attrKeys_.push_back(internAttrKey(key));
            attrTags_.push_back(record.kind);
            attrPayloads_.push_back(record.payload);
            return static_cast<RecordId>(attrKeys_.size() - 1);
        }
        const auto kind = value.kind();
        uint64_t payload = 0;
        Slice slice;
        const auto slicePayload = [&] {
            return static_cast<uint64_t>(slice.offset) | (static_cast<uint64_t>(slice.count) << 32);
        };
        switch (kind) {
        case AttrValueKind::Bool: payload = value.asBool() ? 1 : 0; break;
        case AttrValueKind::Int: { const int64_t item = value.asInt(); std::memcpy(&payload, &item, sizeof(item)); break; }
        case AttrValueKind::Double: { const double item = value.asDouble(); std::memcpy(&payload, &item, sizeof(item)); break; }
        case AttrValueKind::String: payload = internString(value.asString()); break;
        case AttrValueKind::BoolList: {
            const auto items = value.asBoolList();
            slice = {static_cast<uint32_t>(bitPayload_.size()), static_cast<uint32_t>(items.size())};
            bitPayload_.appendGenerated((items.size() + 63) / 64, [&](std::size_t index) {
                const std::size_t i = index * 64;
                uint64_t word = 0;
                for (std::size_t bit = i; bit < std::min(items.size(), i + 64); ++bit)
                    if (items[bit]) word |= uint64_t{1} << (bit - i);
                return word;
            });
            payload = slicePayload(); break;
        }
        case AttrValueKind::IntList: {
            const auto items = value.asIntList();
            slice = {static_cast<uint32_t>(int64Payload_.size()), static_cast<uint32_t>(items.size())};
            int64Payload_.append(items);
            payload = slicePayload(); break;
        }
        case AttrValueKind::DoubleList: {
            const auto items = value.asDoubleList();
            slice = {static_cast<uint32_t>(doublePayload_.size()), static_cast<uint32_t>(items.size())};
            doublePayload_.append(items);
            payload = slicePayload(); break;
        }
        case AttrValueKind::StringList: {
            const auto items = value.asStringList();
            slice = {static_cast<uint32_t>(stringListPayload_.size()), static_cast<uint32_t>(items.size())};
            stringListPayload_.appendGenerated(items.size(), [&](std::size_t i) { return internString(items[i]); });
            payload = slicePayload(); break;
        }
        }
        attrKeys_.push_back(internAttrKey(key));
        attrTags_.push_back(kind);
        attrPayloads_.push_back(payload);
        return static_cast<RecordId>(attrKeys_.size() - 1);
    }

    GraphPayload::RecordId GraphPayload::internStringListAttribute(std::string_view key, std::span<const StringId> values)
    {
        const uint64_t payload = static_cast<uint32_t>(stringListPayload_.size()) |
                                 (static_cast<uint64_t>(values.size()) << 32);
        stringListPayload_.append(values);
        attrKeys_.push_back(internAttrKey(key));
        attrTags_.push_back(AttrValueKind::StringList);
        attrPayloads_.push_back(payload);
        return static_cast<RecordId>(attrKeys_.size() - 1);
    }

    GraphPayload::RecordId GraphPayload::internIntListAttribute(std::string_view key, std::span<const int64_t> values)
    {
        const uint64_t payload = static_cast<uint32_t>(int64Payload_.size()) |
                                 (static_cast<uint64_t>(values.size()) << 32);
        int64Payload_.append(values);
        attrKeys_.push_back(internAttrKey(key));
        attrTags_.push_back(AttrValueKind::IntList);
        attrPayloads_.push_back(payload);
        return static_cast<RecordId>(attrKeys_.size() - 1);
    }

    GraphPayload::RecordId GraphPayload::internSrcLoc(const SrcLoc& loc)
    {
        return internSrcLocView(SrcLocView(loc));
    }

    GraphPayload::RecordId GraphPayload::internSrcLocView(SrcLocView loc)
    {
        const SrcLocRecord record{internString(loc.file), internString(loc.origin),
                                  internString(loc.pass), internString(loc.note), loc.line,
                                  loc.column, loc.endLine, loc.endColumn};
        return internSrcLocRecord(record);
    }

    GraphPayload::RecordId* GraphPayload::findSrcLocSlot(const SrcLocRecord& record)
    {
        // Nearby source lines normally arrive together. Keep their index probes
        // local, but always compare the complete record and bound collision cost.
        const auto mask = srcLocSlots_.size() - 1;
        const uint32_t start = record.file * 2654435761u + record.line * 5u + record.column;
        for (uint32_t i = 0; i < 12; ++i) {
            auto& slot = srcLocSlots_[(start + i) & mask];
            if (!slot || srcLocs_[slot] == record) return &slot;
        }
        return nullptr;
    }

    GraphPayload::RecordId GraphPayload::internSrcLocRecord(const SrcLocRecord& record)
    {
        const auto id = static_cast<RecordId>(srcLocs_.size());
        if (!srcLocSlots_.empty()) {
            if (auto* slot = findSrcLocSlot(record)) {
                if (*slot) return *slot;
                srcLocs_.push_back(record);
                return *slot = id;
            }
        }
        const auto [entry, inserted] = srcLocIds_.try_emplace(record, id);
        if (inserted) {
            try {
                srcLocs_.push_back(record);
            } catch (...) {
                srcLocIds_.erase(entry);
                throw;
            }
        }
        return entry->second;
    }

    std::size_t GraphPayload::SrcLocHash::operator()(const SrcLocRecord& loc) const noexcept
    {
        std::size_t hash = 0;
        for (uint32_t item : {loc.file, loc.origin, loc.pass, loc.note, loc.line, loc.column,
                              loc.endLine, loc.endColumn})
            hash ^= std::hash<uint32_t>{}(item) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
        return hash;
    }

    std::optional<SrcLoc> GraphPayload::srcLocValue(RecordId id) const
    {
        if (!id) return std::nullopt;
        const SrcLocRecord& record = srcLoc(id);
        SrcLoc result;
        result.file = string(record.file);
        result.origin = string(record.origin);
        result.pass = string(record.pass);
        result.note = string(record.note);
        result.line = record.line;
        result.column = record.column;
        result.endLine = record.endLine;
        result.endColumn = record.endColumn;
        return result;
    }

    GraphPayload::RecordId GraphPayload::importSrcLoc(const GraphPayload& source, RecordId id)
    {
        if (!id) return 0;
        const SrcLocRecord& sourceRecord = source.srcLoc(id);
        SrcLocRecord record = sourceRecord;
        record.file = internString(source.string(sourceRecord.file));
        record.origin = internString(source.string(sourceRecord.origin));
        record.pass = internString(source.string(sourceRecord.pass));
        record.note = internString(source.string(sourceRecord.note));
        return internSrcLocRecord(record);
    }

    GraphPayload::AttributeRecord GraphPayload::attribute(RecordId id) const
    {
        if (id == 0 || id >= attrKeys_.size()) throw std::out_of_range("GraphStore attribute id");
        const uint64_t payload = attrPayloads_[id];
        return {attrKeys_[id], attrTags_[id], payload,
                {static_cast<uint32_t>(payload), static_cast<uint32_t>(payload >> 32)}};
    }

    void GraphPayload::replaceAttribute(RecordId target, RecordId replacement)
    {
        attrKeys_[target] = attrKeys_[replacement];
        attrTags_[target] = attrTags_[replacement];
        attrPayloads_[target] = attrPayloads_[replacement];
        // The replacement record was just appended; its variable payload is
        // retained, and any superseded payload is reclaimed by compact().
        attrKeys_.pop_back();
        attrTags_.pop_back();
        attrPayloads_.pop_back();
    }

    const GraphPayload::SrcLocRecord& GraphPayload::srcLoc(RecordId id) const
    {
        if (id == 0 || id >= srcLocs_.size()) throw std::out_of_range("GraphStore SrcLoc id");
        return srcLocs_[id];
    }

    std::span<const int64_t> GraphPayload::int64Payload(Slice slice) const noexcept
    {
        if (slice.offset > int64Payload_.size() || slice.count > int64Payload_.size() - slice.offset)
            return {};
        return int64Payload_.slice(slice.offset, slice.count);
    }

    std::span<const double> GraphPayload::doublePayload(Slice slice) const noexcept
    {
        if (slice.offset > doublePayload_.size() || slice.count > doublePayload_.size() - slice.offset)
            return {};
        return doublePayload_.slice(slice.offset, slice.count);
    }

    std::span<const uint64_t> GraphPayload::bitPayload(Slice slice) const noexcept
    {
        const std::size_t words = (static_cast<std::size_t>(slice.count) + 63) / 64;
        if (slice.offset > bitPayload_.size() || words > bitPayload_.size() - slice.offset)
            return {};
        return bitPayload_.slice(slice.offset, words);
    }

    std::span<const GraphPayload::StringId> GraphPayload::stringListPayload(Slice slice) const noexcept
    {
        if (slice.offset > stringListPayload_.size() || slice.count > stringListPayload_.size() - slice.offset)
            return {};
        return stringListPayload_.slice(slice.offset, slice.count);
    }

    GraphPayload::Stats GraphPayload::stats() const noexcept
    {
        return {0, 0, 0, 0, 0,
                stringPool_->size(), attrKeys_.size() - 1, srcLocs_.size() - 1,
                int64Payload_.size(), doublePayload_.size(), bitPayload_.size(),
                stringListPayload_.size()};
    }

    void GraphPayload::compact()
    {
        stringPool_->compact();
        int64Payload_.shrink_to_fit();
        doublePayload_.shrink_to_fit();
        bitPayload_.shrink_to_fit();
        stringListPayload_.shrink_to_fit();
        attrKeys_.shrink_to_fit();
        attrTags_.shrink_to_fit();
        attrPayloads_.shrink_to_fit();
        srcLocs_.shrink_to_fit();
    }

    namespace
    {
        template <typename T>
        std::span<const T> spanForRange(const std::vector<T> &storage, const Range &range)
        {
            if (range.count == 0)
            {
                return {};
            }
            return std::span<const T>(storage.data() + range.offset, range.count);
        }

        std::string symbolTextOrEmpty(const GraphSymbolTable &symbols, SymbolId sym)
        {
            return sym.valid() ? std::string(symbols.text(sym)) : std::string();
        }

        // Hard invariant for array values (see docs/grh/grh-ir.md "数组类型"):
        // `width` is the total bit width, every shape dimension is positive,
        // the dimension product must not overflow int64 and must divide the
        // total width, and only Logic values may carry a shape.
        int64_t validateValueShape(int64_t width, ValueType type, std::span<const int64_t> shape,
                                   std::string_view context)
        {
            if (shape.empty())
            {
                return 1;
            }
            if (type != ValueType::Logic)
            {
                throw std::runtime_error(std::string(context) + " shape requires a Logic value");
            }
            int64_t elementCount = 1;
            for (const int64_t dim : shape)
            {
                if (dim <= 0)
                {
                    throw std::runtime_error(std::string(context) + " shape dimensions must be positive");
                }
                if (elementCount > std::numeric_limits<int64_t>::max() / dim)
                {
                    throw std::runtime_error(std::string(context) + " shape dimension product overflows int64");
                }
                elementCount *= dim;
            }
            if (width <= 0 || elementCount > width || width % elementCount != 0)
            {
                throw std::runtime_error(std::string(context) +
                                         " shape dimension product must divide the total width");
            }
            return elementCount;
        }

        std::string formatSrcLocForDebug(const std::optional<SrcLoc> &srcLoc)
        {
            if (!srcLoc)
            {
                return {};
            }
            if (!srcLoc->file.empty() && srcLoc->line != 0)
            {
                std::string out = srcLoc->file;
                out.push_back(':');
                out += std::to_string(srcLoc->line);
                if (srcLoc->column != 0)
                {
                    out.push_back(':');
                    out += std::to_string(srcLoc->column);
                }
                return out;
            }
            if (!srcLoc->origin.empty() || !srcLoc->pass.empty() || !srcLoc->note.empty())
            {
                std::string out;
                if (!srcLoc->origin.empty())
                {
                    out.append(srcLoc->origin);
                }
                if (!srcLoc->pass.empty())
                {
                    if (!out.empty())
                    {
                        out.push_back(':');
                    }
                    out.append(srcLoc->pass);
                }
                if (!srcLoc->note.empty())
                {
                    if (!out.empty())
                    {
                        out.push_back(':');
                    }
                    out.append(srcLoc->note);
                }
                return out;
            }
            return {};
        }

        ValueId findPortValue(std::span<const Port> ports, std::string_view name) noexcept
        {
            if (name.empty())
            {
                return ValueId::invalid();
            }
            for (const auto &port : ports)
            {
                if (port.name == name)
                {
                    return port.value;
                }
            }
            return ValueId::invalid();
        }

    } // namespace

    void Graph::cloneContentsTo(Graph& clone) const
    {
        const Graph& source = *this;
        const auto sourceValues = source.values();
        const auto sourceOperations = source.operations();
        clone.reserveSymbolCapacity(sourceValues.size() + sourceOperations.size());
        if (!sourceValues.empty()) clone.reserveValueCapacity(sourceValues.size());
        if (!sourceOperations.empty()) clone.reserveOperationCapacity(sourceOperations.size());
        clone.metadata_ = source.metadata_;
        clone.metadataExtension_ = source.metadataExtension_;
        if (source.semanticTree_) {
            clone.semanticTree_ = source.semanticTree_;
            clone.semanticTree_->clearMembers();
        }

        std::vector<SymbolId> symbolMap(source.symbols_.textById_.size());
        const auto mapSymbol = [&](SymbolId symbol) {
            if (!symbol.valid()) return SymbolId::invalid();
            SymbolId& result = symbolMap.at(symbol.value);
            if (result.valid()) return result;
            const std::string_view text = source.symbolText(symbol);
            if (text.empty()) throw std::runtime_error("Source symbol text is empty during clone");
            result = clone.lookupSymbol(text);
            if (!result.valid()) result = clone.internSymbol(text);
            if (!result.valid()) throw std::runtime_error("Failed to clone symbol: " + std::string(text));
            return result;
        };
        std::vector<GraphPayload::RecordId> srcLocMap(source.store_->GraphPayload::stats().srcLocs + 1);
        const auto copySrcLoc = [&](GraphPayload::RecordId id) {
            if (!id) return GraphPayload::RecordId{0};
            GraphPayload::RecordId& mapped = srcLocMap.at(id);
            if (!mapped) mapped = clone.store_->importSrcLoc(*source.store_, id);
            if (detail::graphProfileEnabled()) {
                const auto& record = source.store_->srcLoc(id);
                const uint64_t bytes = source.store_->string(record.file).size() +
                    source.store_->string(record.origin).size() + source.store_->string(record.pass).size() +
                    source.store_->string(record.note).size();
                profileCounters.srcLocWrites.fetch_add(1, std::memory_order_relaxed);
                profileCounters.srcLocBytes.fetch_add(bytes, std::memory_order_relaxed);
            }
            return mapped;
        };
        std::vector<ValueId> valueMap(source.store_->values_.size() + 1);
        std::unordered_map<uint32_t, OperationId> operationMap;
        for (const auto& binding : source.semanticBindings_)
            if (binding.operation) operationMap.emplace(binding.operation.index, OperationId{});
        for (const auto& use : source.semanticBoundaryUses_)
            if (use.source && use.target && use.user) operationMap.emplace(use.user.index, OperationId{});
        const auto mapValue = [&](ValueId id, const char* error) {
            if (id.graph != source.graphId_ || id.generation || id.index >= valueMap.size() ||
                !valueMap[id.index].valid()) throw std::runtime_error(error);
            return valueMap[id.index];
        };
        for (ValueId sourceId : sourceValues) {
            const auto value = source.store_->values_[sourceId.index - 1];
            const auto mappedSymbol = mapSymbol(value.symbol);
            const ValueId destination = mappedSymbol.valid() ?
                clone.createValue(mappedSymbol, value.width, value.isSigned, value.type, value.shape, value.domain) :
                clone.createTemporaryValue(value.width, value.isSigned, value.type, value.shape, value.domain);
            clone.store_->values_[destination.index - 1].srcLoc = copySrcLoc(value.srcLoc);
            clone.setValueSemanticIds(destination, source.valueSemanticIds(sourceId));
            valueMap[sourceId.index] = destination;
        }
        for (OperationId sourceId : sourceOperations) {
            const auto operation = source.store_->operations_[sourceId.index - 1];
            const auto mappedSymbol = mapSymbol(operation.symbol);
            const OperationId destination = mappedSymbol.valid() ?
                clone.createOperation(operation.kind, mappedSymbol) :
                clone.createTemporaryOperation(operation.kind);
            clone.reserveOpOperandCapacity(destination, operation.operands.size());
            clone.reserveOpResultCapacity(destination, operation.results.size());
            clone.reserveOpAttrCapacity(destination, operation.attrs.size());
            for (AttrRef attr : source.opAttrRange(sourceId))
                clone.setAttrView(destination, attr.key(), attr.value());
            for (ValueId operand : operation.operands)
                clone.addOperand(destination, mapValue(operand, "Missing operand during graph clone"));
            for (ValueId result : operation.results)
                clone.addResult(destination, mapValue(result, "Missing result during graph clone"));
            clone.store_->operations_[destination.index - 1].srcLoc = copySrcLoc(operation.srcLoc);
            clone.setOpSemanticIds(destination, source.opSemanticIds(sourceId));
            if (auto found = operationMap.find(sourceId.index); found != operationMap.end()) found->second = destination;
        }
        for (auto binding : source.semanticBindings_) {
            if (binding.value) binding.value = mapValue(binding.value, "Missing semantic binding during graph clone");
            if (binding.operation) {
                binding.operation = operationMap.at(binding.operation.index);
            }
            clone.addSemanticBinding(std::move(binding));
        }
        for (const auto& slice : source.semanticNodeBitSlices_)
            clone.semanticNodeBitSlices_.push_back(slice);
        for (auto use : source.semanticBoundaryUses_) {
            if (!use.source || !use.target) continue;
            if (use.value) use.value = mapValue(use.value, "Missing semantic boundary value during graph clone");
            if (use.user) use.user = operationMap.at(use.user.index);
            clone.addSemanticBoundaryUse(std::move(use));
        }
        for (const Port& port : source.inputPorts())
            clone.bindInputPort(port.name, mapValue(port.value, "Missing input port value during graph clone"));
        for (const Port& port : source.outputPorts())
            clone.bindOutputPort(port.name, mapValue(port.value, "Missing output port value during graph clone"));
        for (const InoutPort& port : source.inoutPorts())
            clone.bindInoutPort(port.name, mapValue(port.in, "Missing inout port value during graph clone"),
                mapValue(port.out, "Missing inout port value during graph clone"),
                mapValue(port.oe, "Missing inout port value during graph clone"));

        for (const auto srcSym : source.declaredSymbols())
        {
            if (!srcSym.valid())
            {
                continue;
            }
            std::string_view text = source.symbolText(srcSym);
            if (text.empty())
            {
                throw std::runtime_error("Declared symbol text is empty during clone");
            }
            SymbolId dstSym = clone.lookupSymbol(text);
            if (!dstSym.valid())
            {
                dstSym = clone.internSymbol(text);
            }
            if (!dstSym.valid())
            {
                throw std::runtime_error("Failed to clone declared symbol: " + std::string(text));
            }
            clone.addDeclaredSymbol(dstSym);
        }

        for (const auto &srcGroup : source.generateGroups())
        {
            const SymbolId dstScope = mapSymbol(srcGroup.scope);
            const SymbolId dstName = mapSymbol(srcGroup.name);
            const std::size_t dstGroup = clone.addGenerateGroup(dstScope, dstName);
            for (const auto srcSym : srcGroup.symbols)
            {
                if (!srcSym.valid())
                {
                    continue;
                }
                clone.addGenerateGroupSymbol(dstGroup, mapSymbol(srcSym));
            }
        }
    }

    SymbolTable::SymbolTable() : stringPool_(std::make_shared<detail::StringPool>())
    {
        textById_.emplace_back();
    }

    SymbolTable::SymbolTable(const SymbolTable& other)
        : SymbolTable(other, std::make_shared<detail::StringPool>())
    {
    }

    SymbolTable::SymbolTable(const SymbolTable& other, std::shared_ptr<detail::StringPool> strings)
        : stringPool_(std::move(strings))
    {
        textById_.reserve(other.textById_.size());
        symbolsByStringId_.reserve(stringPool_->size() + other.textById_.size());
        textById_.emplace_back();
        for (std::size_t index = 1; index < other.textById_.size(); ++index)
        {
            bindStringId(stringPool_->intern(other.textById_[index]));
        }
    }

    SymbolTable& SymbolTable::operator=(const SymbolTable& other)
    {
        if (this != &other)
        {
            SymbolTable copy(other);
            *this = std::move(copy);
        }
        return *this;
    }

    void SymbolTable::swapStringState(SymbolTable& other) noexcept
    {
        stringPool_.swap(other.stringPool_);
        symbolsByStringId_.swap(other.symbolsByStringId_);
        textById_.swap(other.textById_);
    }

    DesignSymbolTable::DesignSymbolTable()
    {
        symbolByGraph_.push_back(SymbolId::invalid());
    }

    GraphId DesignSymbolTable::allocateGraphId(SymbolId symbol)
    {
        if (!symbol.valid())
        {
            throw std::runtime_error("Graph symbol is invalid");
        }
        if (!valid(symbol))
        {
            throw std::runtime_error("Graph symbol is not in the symbol table");
        }
        if (graphIndexBySymbol_.contains(symbol.value))
        {
            throw std::runtime_error("Graph symbol already has an assigned GraphId");
        }
        GraphId graphId;
        graphId.index = nextGraphIndex_++;
        graphId.generation = 0;
        if (symbolByGraph_.size() <= graphId.index)
        {
            symbolByGraph_.resize(graphId.index + 1);
        }
        symbolByGraph_[graphId.index] = symbol;
        graphIndexBySymbol_[symbol.value] = graphId.index;
        return graphId;
    }

    void DesignSymbolTable::releaseGraphId(SymbolId symbol)
    {
        if (!symbol.valid())
        {
            return;
        }
        auto it = graphIndexBySymbol_.find(symbol.value);
        if (it == graphIndexBySymbol_.end())
        {
            return;
        }
        const uint32_t graphIndex = it->second;
        graphIndexBySymbol_.erase(it);
        if (graphIndex < symbolByGraph_.size())
        {
            symbolByGraph_[graphIndex] = SymbolId::invalid();
        }
    }

    GraphId DesignSymbolTable::lookupGraphId(SymbolId symbol) const noexcept
    {
        if (!symbol.valid())
        {
            return GraphId::invalid();
        }
        auto it = graphIndexBySymbol_.find(symbol.value);
        if (it == graphIndexBySymbol_.end())
        {
            return GraphId::invalid();
        }
        GraphId graphId;
        graphId.index = it->second;
        graphId.generation = 0;
        return graphId;
    }

    SymbolId DesignSymbolTable::symbolForGraph(GraphId graph) const noexcept
    {
        if (!graph.valid())
        {
            return SymbolId::invalid();
        }
        if (graph.index >= symbolByGraph_.size())
        {
            return SymbolId::invalid();
        }
        return symbolByGraph_[graph.index];
    }

    SymbolId SymbolTable::intern(std::string_view text)
    {
        const auto stringId = stringPool_->intern(text);
        if (stringId < symbolsByStringId_.size() && symbolsByStringId_[stringId].valid())
        {
            return symbolsByStringId_[stringId];
        }
        const SymbolId id = bindStringId(stringId);
        if (detail::graphProfileEnabled()) profileCounters.symbolInserts.fetch_add(1, std::memory_order_relaxed);
        return id;
    }

    SymbolId SymbolTable::tryInternFresh(std::string_view text)
    {
        const auto stringId = stringPool_->intern(text);
        if (stringId < symbolsByStringId_.size() && symbolsByStringId_[stringId].valid())
        {
            return SymbolId::invalid();
        }
        const SymbolId id = bindStringId(stringId);
        if (detail::graphProfileEnabled()) profileCounters.symbolInserts.fetch_add(1, std::memory_order_relaxed);
        return id;
    }

    SymbolId SymbolTable::bindStringId(uint32_t stringId)
    {
        if (symbolsByStringId_.size() <= stringId)
        {
            symbolsByStringId_.resize(static_cast<std::size_t>(stringId) + 1);
        }
        const SymbolId id{static_cast<uint32_t>(textById_.size())};
        textById_.push_back(stringPool_->text(stringId));
        symbolsByStringId_[stringId] = id;
        return id;
    }

    SymbolId SymbolTable::lookup(std::string_view text) const
    {
        const auto stringId = stringPool_->lookup(text);
        if ((!stringId && !text.empty()) || stringId >= symbolsByStringId_.size())
        {
            return SymbolId::invalid();
        }
        return symbolsByStringId_[stringId];
    }

    bool SymbolTable::contains(std::string_view text) const
    {
        return lookup(text).valid();
    }

    std::string_view SymbolTable::text(SymbolId id) const
    {
        if (!valid(id))
        {
            throw std::runtime_error("Invalid SymbolId");
        }
        return textById_[id.value];
    }

    bool SymbolTable::valid(SymbolId id) const noexcept
    {
        return id.value != 0 && id.value < textById_.size();
    }

    void SymbolTable::reserve(std::size_t count)
    {
        symbolsByStringId_.reserve(std::max(count + 1, stringPool_->size() + 1));
        textById_.reserve(count + 1);
        stringPool_->reserve(count);
    }

    void ValueId::assertGraph(GraphId expected) const
    {
        if (!expected.valid())
        {
            throw std::runtime_error("Expected GraphId is invalid");
        }
        if (!valid())
        {
            throw std::runtime_error("ValueId is invalid");
        }
        if (!graph.valid())
        {
            throw std::runtime_error("ValueId has invalid GraphId");
        }
        if (graph != expected)
        {
            if (std::getenv("WOLF_DEBUG_GRAPH_ID"))
            {
                std::fprintf(stderr,
                             "[graph-id] value index=%u gen=%u graph=%u/%u expected=%u/%u\n",
                             index, generation, graph.index, graph.generation,
                             expected.index, expected.generation);
            }
            throw std::runtime_error("ValueId used with mismatched GraphId");
        }
    }

    void OperationId::assertGraph(GraphId expected) const
    {
        if (!expected.valid())
        {
            throw std::runtime_error("Expected GraphId is invalid");
        }
        if (!valid())
        {
            throw std::runtime_error("OperationId is invalid");
        }
        if (!graph.valid())
        {
            throw std::runtime_error("OperationId has invalid GraphId");
        }
        if (graph != expected)
        {
            if (std::getenv("WOLF_DEBUG_GRAPH_ID"))
            {
                std::fprintf(stderr,
                             "[graph-id] operation index=%u gen=%u graph=%u/%u expected=%u/%u\n",
                             index, generation, graph.index, graph.generation,
                             expected.index, expected.generation);
            }
            throw std::runtime_error("OperationId used with mismatched GraphId");
        }
    }

    // Erases already clear the liveness column. Filter that column once per
    // requested view instead of searching sparse ID lists on every erase.
    std::span<const OperationId> GraphStore::operations() const noexcept
    {
        if (operationsHaveTombstones_) {
            std::erase_if(liveOperations_, [&](const OperationId& id) { return !operations_.alive_[id.index - 1]; });
            operationsHaveTombstones_ = false;
        }
        return liveOperations_;
    }

    std::span<const ValueId> GraphStore::values() const noexcept
    {
        if (valuesHaveTombstones_) {
            std::erase_if(liveValues_, [&](const ValueId& id) { return !values_.alive_[id.index - 1]; });
            valuesHaveTombstones_ = false;
        }
        return liveValues_;
    }

    GraphStore::GraphStore(GraphId graphId)
        : graphId_(graphId), topology_(std::make_shared<TopologyPools>()),
          values_(topology_), operations_(topology_)
    {
        if (!graphId_.valid()) throw std::runtime_error("GraphStore requires a valid GraphId");
    }

    GraphStore::GraphStore(GraphSymbolTable& symbols, GraphId graphId)
        : GraphPayload(symbols.stringPool_), graphId_(graphId), topology_(std::make_shared<TopologyPools>()),
          values_(topology_), operations_(topology_)
    {
        if (!graphId_.valid()) throw std::runtime_error("GraphStore requires a valid GraphId");
        symbols_ = &symbols;
    }

    void GraphStore::reserveSemanticIds(std::size_t additional)
    {
        auto& payload = topology_->semantics;
        if (additional > std::numeric_limits<uint32_t>::max() - payload.size())
            throw std::length_error("SemanticId pool capacity");
        const std::size_t required = payload.size() + additional;
        if (payload.capacity() >= required) return;
        const std::size_t grown = payload.empty() ? 16 : payload.capacity() + payload.capacity() / 2;
        payload.reserve(std::max(required, std::min<std::size_t>(grown,
            std::numeric_limits<uint32_t>::max())));
    }

    Range GraphStore::storeSemanticIds(std::span<const SemanticId> ids)
    {
        if (ids.empty()) return {};
        auto& payload = topology_->semantics;
        if (ids.size() == 1) {
            const SemanticId id = ids.front();
            reserveSemanticIds(1);
            const Range result{payload.size(), 1};
            payload.push_back(id);
            return result;
        }
        if (ids.size() < 64) {
            std::vector<SemanticId> aliased;
            const std::less<const SemanticId*> before;
            if (!payload.empty() && !before(ids.data(), payload.data()) &&
                before(ids.data(), payload.data() + payload.size())) {
                aliased.assign(ids.begin(), ids.end());
                ids = aliased;
            }
            reserveSemanticIds(ids.size());
            const Range result{payload.size(), ids.size()};
            payload.insert(payload.end(), ids.begin(), ids.end());
            return result;
        }

        std::size_t hash = ids.size();
        for (const SemanticId id : ids)
            hash ^= std::hash<SemanticId>{}(id) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
        const auto found = topology_->semanticListIds.find(hash);
        uint32_t first = found == topology_->semanticListIds.end() ? 0 : found->second;
        for (uint32_t current = first; current; current = topology_->semanticHashNext[current]) {
            const Range candidate = topology_->semanticLists[current];
            const auto existing = std::span<const SemanticId>(payload.data() + candidate.offset, candidate.count);
            if (existing.size() == ids.size() && std::equal(existing.begin(), existing.end(), ids.begin()))
                return candidate;
        }

        constexpr std::size_t cacheLimit = 4096;
        if (topology_->semanticLists.size() > cacheLimit) {
            topology_->semanticListIds.clear();
            topology_->semanticLists.resize(1);
            topology_->semanticHashNext.resize(1);
            first = 0;
        }
        std::vector<SemanticId> aliased;
        const std::less<const SemanticId*> before;
        if (!payload.empty() && !before(ids.data(), payload.data()) &&
            before(ids.data(), payload.data() + payload.size())) {
            aliased.assign(ids.begin(), ids.end());
            ids = aliased;
        }
        reserveSemanticIds(ids.size());
        if (topology_->semanticLists.size() >= std::numeric_limits<uint32_t>::max())
            throw std::length_error("SemanticId list record capacity");
        const Range result{payload.size(), ids.size()};
        payload.insert(payload.end(), ids.begin(), ids.end());
        topology_->semanticLists.push_back(result);
        topology_->semanticHashNext.push_back(first);
        topology_->semanticListIds.insert_or_assign(hash,
            static_cast<uint32_t>(topology_->semanticLists.size() - 1));
        return result;
    }

    Range GraphStore::storeMutableOpSemanticIds(std::size_t row, std::span<const SemanticId> ids)
    {
        auto& payload = topology_->semantics;
        auto [entry, inserted] = topology_->mutableOpSemanticBlocks.try_emplace(row);
        auto& record = entry->second;
        auto& block = record.storage;
        record.slots.clear();
        record.slotsValid = false;
        const auto current = operations_.semantics_[row];
        if (inserted || current.offset != block.offset || current.count > block.count || ids.size() > block.count) {
            const auto available = std::numeric_limits<uint32_t>::max() - payload.size();
            if (ids.size() > available) throw std::length_error("SemanticId pool capacity");
            const auto requested = std::max<std::size_t>(128, ids.size());
            const auto capacity = std::min<std::size_t>(available, requested + requested / 2);
            reserveSemanticIds(capacity);
            const auto offset = payload.size();
            payload.resize(offset + capacity);
            block = {offset, capacity};
        }
        // These blocks never enter the immutable-list cache or alias another
        // entity's range. The caller owns ids independently of this payload.
        std::copy(ids.begin(), ids.end(), payload.begin() + block.offset);
        return {block.offset, ids.size()};
    }

    GraphStore::Stats GraphStore::stats() const noexcept
    {
        Stats result = GraphPayload::stats();
        result.shapes = topology_->shapes.ranges.size() - 1;
        result.shapeDims = topology_->shapes.dims.size();
        result.useSlots = topology_->users.size();
        result.operandIndexSlots = topology_->operandUseIndices.size();
        result.semanticIds = topology_->semantics.size();
        result.semanticLists = topology_->semanticLists.size() - 1;
        for (std::size_t i = 0; i < operations_.size(); ++i) {
            const auto op = operations_[i];
            if (!op.alive) continue;
            ++result.operations;
            result.operands += op.operands.size();
            result.results += op.results.size();
        }
        for (std::size_t i = 0; i < values_.size(); ++i) {
            if (!values_[i].alive) continue;
            ++result.values;
            result.uses += valueUsers_[i].size();
        }
        return result;
    }

    void GraphStore::compact()
    {
        compactImpl(true);
    }

    void GraphStore::compactImpl(bool sortPorts)
    {
        std::vector<uint32_t> valueRemap(values_.size() + 1, 0);
        std::vector<uint32_t> opRemap(operations_.size() + 1, 0);
        std::size_t valueCount = 0, opCount = 0;
        for (std::size_t i = 0; i < values_.size(); ++i)
            if (values_.alive_[i]) valueRemap[i + 1] = static_cast<uint32_t>(++valueCount);
        std::size_t operands = 0, results = 0, attributes = 0;
        for (std::size_t i = 0; i < operations_.size(); ++i) {
            if (!operations_.alive_[i]) continue;
            opRemap[i + 1] = static_cast<uint32_t>(++opCount);
            operands += operations_.operands_[i].size();
            results += operations_.results_[i].size();
            attributes += operations_.attrs_[i].size();
        }

        const auto remapValue = [&](ValueId value) {
            value.assertGraph(graphId_);
            if (!value.index || value.index >= valueRemap.size())
                throw std::runtime_error("ValueId out of range during freeze");
            if (!valueRemap[value.index])
                throw std::runtime_error("ValueId refers to erased value during freeze");
            return ValueId{valueRemap[value.index], 0, graphId_};
        };
        const auto remapOp = [&](OperationId op) {
            if (!op.valid()) return OperationId::invalid();
            op.assertGraph(graphId_);
            if (op.index >= opRemap.size()) throw std::runtime_error("OperationId out of range during freeze");
            return opRemap[op.index] ? OperationId{opRemap[op.index], 0, graphId_} : OperationId::invalid();
        };

        // Repack into the same column layout. No immutable representation or
        // thaw is created: the prepared columns replace the old columns only
        // after validation and allocation have succeeded.
        GraphStore next(graphId_);
        next.symbols_ = symbols_;
        std::vector<RecordId> srcLocRemap(GraphPayload::stats().srcLocs + 1, 0);
        const auto remapSrcLoc = [&](RecordId id) {
            if (!id) return RecordId{0};
            RecordId& mapped = srcLocRemap.at(id);
            if (!mapped) mapped = next.importSrcLoc(*this, id);
            return mapped;
        };
        const auto copySemantics = [&](Range range) {
            if (!range.count) return Range{};
            const auto& sourceIds = topology_->semantics;
            if (range.offset > sourceIds.size() || range.count > sourceIds.size() - range.offset)
                throw std::out_of_range("semantic list is out of range during compact");
            return next.storeSemanticIds(std::span<const SemanticId>(
                sourceIds.data() + range.offset, range.count));
        };
        // Keep some space for the next rewrite. The pool sizes are exact
        // for the surviving slices, including repeated uses of an operand.
        next.reserveValues(valueCount + (sortPorts ? 0 : valueCount / 16));
        next.reserveOperations(opCount + (sortPorts ? 0 : opCount / 16));
        next.reserveSymbols(symbols_ ? symbolIndex_.size() : sparseSymbols_.size());
        next.topology_->operands.reserve(operands);
        next.topology_->operandUseIndices.reserve(operands);
        next.topology_->users.reserve(operands);
        next.topology_->results.reserve(results);
        next.topology_->attrs.reserve(attributes);
        next.attrKeys_.reserve(attributes + 1);
        next.attrTags_.reserve(attributes + 1);
        next.attrPayloads_.reserve(attributes + 1);
        next.reserveSrcLocRecords(std::min(valueCount + opCount, srcLocs_.size() - 1));
        for (std::size_t i = 0; i < values_.size(); ++i) {
            if (!values_.alive_[i]) continue;
            const auto source = values_[i];
            auto value = next.values_.emplace_back();
            value.symbol = source.symbol;
            value.width = source.width;
            value.isSigned = source.isSigned;
            value.type = source.type;
            value.domain = source.domain;
            value.shape.set(source.shape);
            value.isInput = source.isInput;
            value.isOutput = source.isOutput;
            value.isInout = source.isInout;
            value.definingOp = remapOp(source.definingOp);
            value.srcLoc = remapSrcLoc(source.srcLoc);
            value.semantics = copySemantics(source.semantics);
            next.valueUsers_.emplace_back(next.topology_->users);
            next.valueUsers_.back().reserve(valueUsers_[i].size());
            next.liveValues_.push_back(ValueId{valueRemap[i + 1], 0, graphId_});
            if (value.symbol.valid())
                next.bindSymbol(value.symbol, SymbolKind::kValue, valueRemap[i + 1], "Value");
        }
        for (std::size_t i = 0; i < operations_.size(); ++i) {
            if (!operations_.alive_[i]) continue;
            const auto source = operations_[i];
            auto operation = next.operations_.emplace_back();
            operation.kind = source.kind;
            operation.symbol = source.symbol;
            operation.srcLoc = remapSrcLoc(source.srcLoc);
            operation.semantics = copySemantics(source.semantics);
            operation.operands.reserve(source.operands.size());
            operation.operandUseIndices.reserve(source.operands.size());
            operation.results.reserve(source.results.size());
            operation.attrs.reserve(source.attrs.size());
            for (ValueId operand : source.operands) operation.operands.push_back(remapValue(operand));
            for (ValueId result : source.results) operation.results.push_back(remapValue(result));
            for (const RecordId attr : source.attrs)
                operation.attrs.push_back(next.internAttribute(string(attribute(attr).key), AttrValueView(this, attr)));
            const OperationId id{opRemap[i + 1], 0, graphId_};
            next.liveOperations_.push_back(id);
            if (operation.symbol.valid())
                next.bindSymbol(operation.symbol, SymbolKind::kOperation, id.index, "Operation");
            next.addOpUses(id, operation.operands);
        }
        next.inputPorts_.reserve(inputPorts_.size());
        next.outputPorts_.reserve(outputPorts_.size());
        next.inoutPorts_.reserve(inoutPorts_.size());
        for (const Port& port : inputPorts_) next.inputPorts_.push_back({port.name, remapValue(port.value)});
        for (const Port& port : outputPorts_) next.outputPorts_.push_back({port.name, remapValue(port.value)});
        for (const InoutPort& port : inoutPorts_)
            next.inoutPorts_.push_back({port.name, remapValue(port.in), remapValue(port.out), remapValue(port.oe)});
        if (sortPorts) {
            const auto portLess = [](const auto& lhs, const auto& rhs) { return lhs.name < rhs.name; };
            std::sort(next.inputPorts_.begin(), next.inputPorts_.end(), portLess);
            std::sort(next.outputPorts_.begin(), next.outputPorts_.end(), portLess);
            std::sort(next.inoutPorts_.begin(), next.inoutPorts_.end(), portLess);
        }
        next.topology_->operands.shrink_to_fit();
        next.topology_->results.shrink_to_fit();
        next.topology_->operandUseIndices.shrink_to_fit();
        next.topology_->users.shrink_to_fit();
        next.topology_->attrs.shrink_to_fit();
        next.topology_->semantics.shrink_to_fit();
        next.topology_->shapes.dims.shrink_to_fit();
        next.topology_->shapes.ranges.shrink_to_fit();
        next.topology_->shapes.hashNext.shrink_to_fit();
        std::optional<SymbolTable> nextSymbols;
        if (symbols_) nextSymbols = SymbolTable(*symbols_, next.stringPool_);
        next.GraphPayload::compact();
        static_assert(std::is_nothrow_move_assignable_v<GraphStore>);
        if (nextSymbols) symbols_->swapStringState(*nextSymbols);
        *this = std::move(next);
        if (detail::graphProfileEnabled()) profileCounters.freezeCount.fetch_add(1, std::memory_order_relaxed);
    }

    void GraphStore::reserveValues(std::size_t count)
    {
        values_.reserve(count);
        valueUsers_.reserve(count);
        liveValues_.reserve(count);
    }

    void GraphStore::reserveOperations(std::size_t count)
    {
        operations_.reserve(count);
        liveOperations_.reserve(count);
    }

    void GraphStore::reserveSymbols(std::size_t count)
    {
        if (symbols_) symbolIndex_.reserve(count);
        else sparseSymbols_.reserve(count);
    }

    void GraphStore::reserveOpOperands(OperationId op, std::size_t count)
    {
        const auto row = opIndex(op);
        operations_.operands_[row].reserve(count);
        operations_.operandUseIndices_[row].reserve(count);
    }

    void GraphStore::reserveOpResults(OperationId op, std::size_t count)
    {
        operations_.results_[opIndex(op)].reserve(count);
    }

    void GraphStore::reserveOpAttrs(OperationId op, std::size_t count)
    {
        operations_.attrs_[opIndex(op)].reserve(count);
    }

    ValueId GraphStore::addValue(SymbolId sym, int32_t width, bool isSigned, ValueType type,
                                   std::span<const int64_t> shape, LogicDomain domain,
                                   bool allowInvalidSymbol)
    {
        // Normalize scalar fields without copying the borrowed shape twice.
        const LogicalType logical = LogicalType{type, width, isSigned, domain, {}}.normalized();
        validateValueShape(width, type, shape, "LogicalType");
        width = logical.width;
        isSigned = logical.isSigned;
        domain = logical.domain;
        if (sym.valid() || !allowInvalidSymbol) validateSymbol(sym, "Value");

        ValueId id;
        id.index = static_cast<uint32_t>(values_.size() + 1);
        id.generation = 0;
        id.graph = graphId_;
        if (sym.valid()) bindSymbol(sym, SymbolKind::kValue, id.index, "Value");
        auto data = values_.emplace_back();
        data.symbol = sym;
        data.width = width;
        data.isSigned = isSigned;
        data.type = type;
        data.domain = domain;
        data.shape.set(shape);
        valueUsers_.emplace_back(topology_->users);
        liveValues_.push_back(id);
        if (detail::graphProfileEnabled()) profileCounters.valueAllocations.fetch_add(1, std::memory_order_relaxed);
        return id;
    }

    OperationId GraphStore::addOp(OperationKind kind, SymbolId sym, bool allowInvalidSymbol)
    {
        if (sym.valid() || !allowInvalidSymbol) validateSymbol(sym, "Operation");

        OperationId id;
        id.index = static_cast<uint32_t>(operations_.size() + 1);
        id.generation = 0;
        id.graph = graphId_;
        if (sym.valid()) bindSymbol(sym, SymbolKind::kOperation, id.index, "Operation");
        auto data = operations_.emplace_back();
        data.kind = kind;
        data.symbol = sym;
        liveOperations_.push_back(id);
        if (detail::graphProfileEnabled()) profileCounters.operationAllocations.fetch_add(1, std::memory_order_relaxed);
        return id;
    }

    void GraphStore::addOperand(OperationId op, ValueId value)
    {
        const std::size_t opIdx = opIndex(op);
        const std::size_t valIdx = valueIndex(value);
        if (!operations_.alive_[opIdx])
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }
        if (!values_.alive_[valIdx])
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        auto &operands = operations_.operands_[opIdx];
        operands.push_back(value);
        addValueUser(value, op, operands.size() - 1);
    }

    void GraphStore::insertOperand(OperationId op, std::size_t index, ValueId value)
    {
        const std::size_t opIdx = opIndex(op);
        const std::size_t valIdx = valueIndex(value);
        if (!operations_[opIdx].alive)
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }
        if (!values_[valIdx].alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        auto &operands = operations_[opIdx].operands;
        if (index > operands.size())
        {
            throw std::runtime_error("Operand index out of range");
        }
        const std::vector<ValueId> oldOperands = operands;
        operands.insert(operands.begin() + static_cast<std::ptrdiff_t>(index), value);
        removeOpUses(op, oldOperands);
        addOpUses(op, operands);
    }

    void GraphStore::addResult(OperationId op, ValueId value)
    {
        const std::size_t opIdx = opIndex(op);
        const std::size_t valIdx = valueIndex(value);
        if (!operations_.alive_[opIdx])
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }
        if (!values_.alive_[valIdx])
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        auto& definingOp = values_.definingOp_[valIdx];
        if (definingOp.valid())
        {
            auto describeValue = [&](ValueId id) -> std::string {
                if (!id.valid())
                {
                    return "value=<invalid>";
                }
                std::string out = "value_" + std::to_string(id.index);
                if (id.graph != graphId_)
                {
                    out += " graph_mismatch";
                    return out;
                }
                const std::size_t idx = static_cast<std::size_t>(id.index);
                if (idx == 0 || idx > values_.size())
                {
                    out += " out_of_range";
                    return out;
                }
                const auto valueData = values_[idx - 1];
                if (symbols_ && valueData.symbol.valid())
                {
                    out += " (" + std::string(symbols_->text(valueData.symbol)) + ")";
                }
                out += " w=" + std::to_string(valueData.width);
                out += valueData.isSigned ? " signed" : " unsigned";
                if (valueData.isInput)
                {
                    out += " input";
                }
                if (valueData.isOutput)
                {
                    out += " output";
                }
                const std::string loc = formatSrcLocForDebug(srcLocValue(valueData.srcLoc));
                if (!loc.empty())
                {
                    out += " @";
                    out += loc;
                }
                return out;
            };
            auto describeOp = [&](OperationId id) -> std::string {
                if (!id.valid())
                {
                    return "op=<invalid>";
                }
                std::string out = "op_" + std::to_string(id.index);
                if (id.graph != graphId_)
                {
                    out += " graph_mismatch";
                    return out;
                }
                const std::size_t idx = static_cast<std::size_t>(id.index);
                if (idx == 0 || idx > operations_.size())
                {
                    out += " out_of_range";
                    return out;
                }
                const auto opData = operations_[idx - 1];
                out += " kind=";
                out += std::string(toString(opData.kind));
                if (symbols_ && opData.symbol.valid())
                {
                    out += " (" + std::string(symbols_->text(opData.symbol)) + ")";
                }
                const std::string loc = formatSrcLocForDebug(srcLocValue(opData.srcLoc));
                if (!loc.empty())
                {
                    out += " @";
                    out += loc;
                }
                return out;
            };

            std::string message = "Value already has a defining operation; ";
            message += describeValue(value);
            message += "; new_def=";
            message += describeOp(op);
            message += "; existing_def=";
            message += describeOp(definingOp);
            throw std::runtime_error(message);
        }
        definingOp = op;
        if (!values_.srcLoc_[valIdx]) values_.srcLoc_[valIdx] = operations_.srcLoc_[opIdx];
        operations_.results_[opIdx].push_back(value);
    }

    void GraphStore::insertResult(OperationId op, std::size_t index, ValueId value)
    {
        const std::size_t opIdx = opIndex(op);
        const std::size_t valIdx = valueIndex(value);
        if (!operations_[opIdx].alive)
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }
        if (!values_[valIdx].alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        auto &results = operations_[opIdx].results;
        if (index > results.size())
        {
            throw std::runtime_error("Result index out of range");
        }
        auto data = values_[valIdx];
        if (data.definingOp.valid())
        {
            auto describeValue = [&](ValueId id) -> std::string {
                if (!id.valid())
                {
                    return "value=<invalid>";
                }
                std::string out = "value_" + std::to_string(id.index);
                if (id.graph != graphId_)
                {
                    out += " graph_mismatch";
                    return out;
                }
                const std::size_t idx = static_cast<std::size_t>(id.index);
                if (idx == 0 || idx > values_.size())
                {
                    out += " out_of_range";
                    return out;
                }
                const auto valueData = values_[idx - 1];
                if (symbols_ && valueData.symbol.valid())
                {
                    out += " (" + std::string(symbols_->text(valueData.symbol)) + ")";
                }
                out += " w=" + std::to_string(valueData.width);
                out += valueData.isSigned ? " signed" : " unsigned";
                if (valueData.isInput)
                {
                    out += " input";
                }
                if (valueData.isOutput)
                {
                    out += " output";
                }
                const std::string loc = formatSrcLocForDebug(srcLocValue(valueData.srcLoc));
                if (!loc.empty())
                {
                    out += " @";
                    out += loc;
                }
                return out;
            };
            auto describeOp = [&](OperationId id) -> std::string {
                if (!id.valid())
                {
                    return "op=<invalid>";
                }
                std::string out = "op_" + std::to_string(id.index);
                if (id.graph != graphId_)
                {
                    out += " graph_mismatch";
                    return out;
                }
                const std::size_t idx = static_cast<std::size_t>(id.index);
                if (idx == 0 || idx > operations_.size())
                {
                    out += " out_of_range";
                    return out;
                }
                const auto opData = operations_[idx - 1];
                out += " kind=";
                out += std::string(toString(opData.kind));
                if (symbols_ && opData.symbol.valid())
                {
                    out += " (" + std::string(symbols_->text(opData.symbol)) + ")";
                }
                const std::string loc = formatSrcLocForDebug(srcLocValue(opData.srcLoc));
                if (!loc.empty())
                {
                    out += " @";
                    out += loc;
                }
                return out;
            };

            std::string message = "Value already has a defining operation; ";
            message += describeValue(value);
            message += "; new_def=";
            message += describeOp(op);
            message += "; existing_def=";
            message += describeOp(data.definingOp);
            throw std::runtime_error(message);
        }
        data.definingOp = op;
        if (!data.srcLoc && operations_[opIdx].srcLoc)
        {
            data.srcLoc = operations_[opIdx].srcLoc;
        }
        results.insert(results.begin() + static_cast<std::ptrdiff_t>(index), value);
    }

    void GraphStore::replaceOperand(OperationId op, std::size_t index, ValueId value)
    {
        const std::size_t opIdx = opIndex(op);
        const std::size_t valIdx = valueIndex(value);
        if (!operations_[opIdx].alive)
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }
        if (!values_[valIdx].alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        auto &operands = operations_[opIdx].operands;
        if (index >= operands.size())
        {
            throw std::runtime_error("Operand index out of range");
        }
        const ValueId current = operands[index];
        if (current == value)
        {
            return;
        }
        operands[index] = value;
        removeValueUser(current, op, index);
        addValueUser(value, op, index);
    }

    void GraphStore::replaceOperands(OperationId op, std::span<const ValueId> values)
    {
        slang::SmallVector<ValueId, 4> replacements;
        replacements.append(values.begin(), values.end());
        const std::size_t opIdx = opIndex(op);
        if (!operations_[opIdx].alive)
            throw std::runtime_error("OperationId refers to erased operation");
        for (const auto value : replacements)
            if (!values_[valueIndex(value)].alive)
                throw std::runtime_error("ValueId refers to erased value");
        auto& operands = operations_[opIdx].operands;
        operands.reserve(replacements.size());
        operations_[opIdx].operandUseIndices.reserve(replacements.size());
        removeOpUses(op, operands);
        operands.clear();
        for (const auto value : replacements) {
            operands.push_back(value);
            addValueUser(value, op, operands.size() - 1);
        }
    }

    void GraphStore::replaceResult(OperationId op, std::size_t index, ValueId value)
    {
        const std::size_t opIdx = opIndex(op);
        if (!operations_[opIdx].alive)
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }
        const std::size_t valIdx = valueIndex(value);
        if (!values_[valIdx].alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }

        auto &results = operations_[opIdx].results;
        if (index >= results.size())
        {
            throw std::runtime_error("Result index out of range");
        }

        const ValueId current = results[index];
        if (current == value)
        {
            return;
        }
        if (values_[valIdx].definingOp.valid())
        {
            auto describeValue = [&](ValueId id) -> std::string {
                if (!id.valid())
                {
                    return "value=<invalid>";
                }
                std::string out = "value_" + std::to_string(id.index);
                if (id.graph != graphId_)
                {
                    out += " graph_mismatch";
                    return out;
                }
                const std::size_t idx = static_cast<std::size_t>(id.index);
                if (idx == 0 || idx > values_.size())
                {
                    out += " out_of_range";
                    return out;
                }
                const auto valueData = values_[idx - 1];
                if (symbols_ && valueData.symbol.valid())
                {
                    out += " (" + std::string(symbols_->text(valueData.symbol)) + ")";
                }
                out += " w=" + std::to_string(valueData.width);
                out += valueData.isSigned ? " signed" : " unsigned";
                if (valueData.isInput)
                {
                    out += " input";
                }
                if (valueData.isOutput)
                {
                    out += " output";
                }
                const std::string loc = formatSrcLocForDebug(srcLocValue(valueData.srcLoc));
                if (!loc.empty())
                {
                    out += " @";
                    out += loc;
                }
                return out;
            };
            auto describeOp = [&](OperationId id) -> std::string {
                if (!id.valid())
                {
                    return "op=<invalid>";
                }
                std::string out = "op_" + std::to_string(id.index);
                if (id.graph != graphId_)
                {
                    out += " graph_mismatch";
                    return out;
                }
                const std::size_t idx = static_cast<std::size_t>(id.index);
                if (idx == 0 || idx > operations_.size())
                {
                    out += " out_of_range";
                    return out;
                }
                const auto opData = operations_[idx - 1];
                out += " kind=";
                out += std::string(toString(opData.kind));
                if (symbols_ && opData.symbol.valid())
                {
                    out += " (" + std::string(symbols_->text(opData.symbol)) + ")";
                }
                const std::string loc = formatSrcLocForDebug(srcLocValue(opData.srcLoc));
                if (!loc.empty())
                {
                    out += " @";
                    out += loc;
                }
                return out;
            };

            std::string message = "Value already has a defining operation while replacing result ";
            message += std::to_string(index);
            message += "; ";
            message += describeValue(value);
            message += "; new_def=";
            message += describeOp(op);
            message += "; existing_def=";
            message += describeOp(values_[valIdx].definingOp);
            throw std::runtime_error(message);
        }

        const std::size_t currentIdx = valueIndex(current);
        if (values_[currentIdx].definingOp == op)
        {
            values_[currentIdx].definingOp = OperationId::invalid();
        }
        values_[valIdx].definingOp = op;
        results[index] = value;
    }

    void GraphStore::replaceAllUses(ValueId from, ValueId to)
    {
        replaceAllUsesInternal(from, to, std::nullopt);
    }

    bool GraphStore::eraseOperand(OperationId op, std::size_t index)
    {
        const std::size_t opIdx = opIndex(op);
        if (!operations_[opIdx].alive)
        {
            return false;
        }
        auto &operands = operations_[opIdx].operands;
        if (index >= operands.size())
        {
            return false;
        }
        auto& indices = operations_[opIdx].operandUseIndices;
        if (indices.size() != operands.size())
            throw std::runtime_error("Value use-list out of sync with operands");
        removeValueUser(operands[index], op, index);
        // The removal may move another occurrence of this value, including a
        // later operand of this same op. Read its repaired slot before shifting.
        for (std::size_t previous = index + 1; previous < operands.size(); ++previous) {
            auto& users = valueUsers_[valueIndex(operands[previous])];
            const auto slot = indices[previous];
            if (slot >= users.size() || users[slot].operation != op || users[slot].operandIndex != previous)
                throw std::runtime_error("Value use-list out of sync with operands");
            users[slot].operandIndex = static_cast<uint32_t>(previous - 1);
        }
        operands.erase(operands.begin() + static_cast<std::ptrdiff_t>(index));
        indices.erase(indices.begin() + static_cast<std::ptrdiff_t>(index));
        return true;
    }

    bool GraphStore::eraseResult(OperationId op, std::size_t index)
    {
        const std::size_t opIdx = opIndex(op);
        if (!operations_[opIdx].alive)
        {
            return false;
        }
        auto &results = operations_[opIdx].results;
        if (index >= results.size())
        {
            return false;
        }
        const ValueId value = results[index];
        const std::size_t valIdx = valueIndex(value);
        if (!values_[valIdx].alive)
        {
            return false;
        }
        if (countValueUses(value, std::nullopt) != 0)
        {
            return false;
        }
        if (values_[valIdx].isInput || values_[valIdx].isOutput)
        {
            return false;
        }
        for (const auto &port : inoutPorts_)
        {
            if (port.in == value || port.out == value || port.oe == value)
            {
                return false;
            }
        }
        values_[valIdx].definingOp = OperationId::invalid();
        results.erase(results.begin() + static_cast<std::ptrdiff_t>(index));
        return true;
    }

    bool GraphStore::eraseOp(OperationId op)
    {
        const std::size_t opIdx = opIndex(op);
        if (!operations_.alive_[opIdx])
        {
            return false;
        }
        const auto &results = operations_.results_[opIdx];
        for (const auto &result : results)
        {
            if (countValueUses(result, op) != 0)
            {
                return false;
            }
        }
        for (const auto &result : results)
        {
            const std::size_t valIdx = valueIndex(result);
            if (values_.definingOp_[valIdx] == op)
            {
                values_.definingOp_[valIdx] = OperationId::invalid();
            }
        }
        removeOpUses(op, operations_.operands_[opIdx]);
        const SymbolId symbol = operations_.symbol_[opIdx];
        if (symbol.valid())
        {
            unbindSymbol(symbol, SymbolKind::kOperation, static_cast<uint32_t>(opIdx + 1));
        }
        operations_.alive_[opIdx] = false;
        operationsHaveTombstones_ = true;
        return true;
    }

    bool GraphStore::eraseOpUnchecked(OperationId op)
    {
        const std::size_t opIdx = opIndex(op);
        if (!operations_.alive_[opIdx])
        {
            return false;
        }
        const auto &results = operations_.results_[opIdx];
        for (const auto &result : results)
        {
            const std::size_t valIdx = valueIndex(result);
            if (values_.definingOp_[valIdx] == op)
            {
                values_.definingOp_[valIdx] = OperationId::invalid();
            }
        }
        removeOpUses(op, operations_.operands_[opIdx]);
        const SymbolId symbol = operations_.symbol_[opIdx];
        if (symbol.valid())
        {
            unbindSymbol(symbol, SymbolKind::kOperation, static_cast<uint32_t>(opIdx + 1));
        }
        operations_.alive_[opIdx] = false;
        operationsHaveTombstones_ = true;
        return true;
    }

    bool GraphStore::eraseOp(OperationId op, std::span<const ValueId> replacementResults)
    {
        const std::size_t opIdx = opIndex(op);
        if (!operations_.alive_[opIdx])
        {
            return false;
        }
        const auto &results = operations_.results_[opIdx];
        if (replacementResults.size() != results.size())
        {
            return false;
        }
        for (const auto &value : replacementResults)
        {
            const std::size_t valIdx = valueIndex(value);
            if (!values_.alive_[valIdx])
            {
                throw std::runtime_error("Replacement value is erased");
            }
        }
        for (std::size_t i = 0; i < results.size(); ++i)
        {
            const ValueId from = results[i];
            const ValueId to = replacementResults[i];
            if (from == to)
            {
                continue;
            }
            replaceAllUsesInternal(from, to, op);
        }
        for (const auto &result : results)
        {
            const std::size_t valIdx = valueIndex(result);
            if (values_.definingOp_[valIdx] == op)
            {
                values_.definingOp_[valIdx] = OperationId::invalid();
            }
        }
        removeOpUses(op, operations_.operands_[opIdx]);
        const SymbolId symbol = operations_.symbol_[opIdx];
        if (symbol.valid())
        {
            unbindSymbol(symbol, SymbolKind::kOperation, static_cast<uint32_t>(opIdx + 1));
        }
        operations_.alive_[opIdx] = false;
        operationsHaveTombstones_ = true;
        return true;
    }

    bool GraphStore::eraseValue(ValueId value)
    {
        const std::size_t valIdx = valueIndex(value);
        if (!values_.alive_[valIdx])
        {
            return false;
        }
        if (countValueUses(value, std::nullopt) != 0)
        {
            return false;
        }
        if (values_.isInput_[valIdx] || values_.isOutput_[valIdx])
        {
            return false;
        }
        for (const auto &port : inoutPorts_)
        {
            if (port.in == value || port.out == value || port.oe == value)
            {
                return false;
            }
        }
        if (values_.definingOp_[valIdx].valid())
        {
            return false;
        }
        const SymbolId symbol = values_.symbol_[valIdx];
        if (symbol.valid())
        {
            unbindSymbol(symbol, SymbolKind::kValue, static_cast<uint32_t>(valIdx + 1));
        }
        valueUsers_[valIdx].clear();
        values_.alive_[valIdx] = false;
        valuesHaveTombstones_ = true;
        return true;
    }

    bool GraphStore::eraseValueUnchecked(ValueId value)
    {
        const std::size_t valIdx = valueIndex(value);
        if (!values_.alive_[valIdx])
        {
            return false;
        }
        if (values_.isInput_[valIdx] || values_.isOutput_[valIdx])
        {
            return false;
        }
        for (const auto &port : inoutPorts_)
        {
            if (port.in == value || port.out == value || port.oe == value)
            {
                return false;
            }
        }
        if (values_.definingOp_[valIdx].valid())
        {
            return false;
        }
        const SymbolId symbol = values_.symbol_[valIdx];
        if (symbol.valid())
        {
            unbindSymbol(symbol, SymbolKind::kValue, static_cast<uint32_t>(valIdx + 1));
        }
        values_.alive_[valIdx] = false;
        valuesHaveTombstones_ = true;
        return true;
    }

    void GraphStore::bindPort(std::vector<Port> &ports, std::string_view name, ValueId value, std::string_view context)
    {
        if (name.empty())
        {
            throw std::runtime_error(std::string(context) + " name is empty");
        }
        const std::size_t valIdx = valueIndex(value);
        if (!values_[valIdx].alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        bool updated = false;
        for (auto &port : ports)
        {
            if (port.name == name)
            {
                port.value = value;
                updated = true;
                break;
            }
        }
        if (!updated)
        {
            ports.push_back(Port{std::string(name), value});
        }
        recomputePortFlags();
    }

    void GraphStore::bindInputPorts(std::span<const Port> ports)
    {
        for (const auto &port : ports)
        {
            if (port.name.empty())
            {
                throw std::runtime_error("Input port name is empty");
            }
            const std::size_t valIdx = valueIndex(port.value);
            if (!values_[valIdx].alive)
            {
                throw std::runtime_error("ValueId refers to erased value");
            }
            bool updated = false;
            for (auto &entry : inputPorts_)
            {
                if (entry.name == port.name)
                {
                    entry.value = port.value;
                    updated = true;
                    break;
                }
            }
            if (!updated)
            {
                inputPorts_.push_back(Port{port.name, port.value});
            }
        }
        recomputePortFlags();
    }

    void GraphStore::bindOutputPorts(std::span<const Port> ports)
    {
        for (const auto &port : ports)
        {
            if (port.name.empty())
            {
                throw std::runtime_error("Output port name is empty");
            }
            const std::size_t valIdx = valueIndex(port.value);
            if (!values_[valIdx].alive)
            {
                throw std::runtime_error("ValueId refers to erased value");
            }
            bool updated = false;
            for (auto &entry : outputPorts_)
            {
                if (entry.name == port.name)
                {
                    entry.value = port.value;
                    updated = true;
                    break;
                }
            }
            if (!updated)
            {
                outputPorts_.push_back(Port{port.name, port.value});
            }
        }
        recomputePortFlags();
    }

    void GraphStore::bindInoutPorts(std::span<const InoutPort> ports)
    {
        for (const auto &port : ports)
        {
            if (port.name.empty())
            {
                throw std::runtime_error("Inout port name is empty");
            }
            const std::size_t inIdx = valueIndex(port.in);
            const std::size_t outIdx = valueIndex(port.out);
            const std::size_t oeIdx = valueIndex(port.oe);
            if (!values_[inIdx].alive || !values_[outIdx].alive || !values_[oeIdx].alive)
            {
                throw std::runtime_error("ValueId refers to erased value");
            }
            bool updated = false;
            for (auto &entry : inoutPorts_)
            {
                if (entry.name == port.name)
                {
                    entry.in = port.in;
                    entry.out = port.out;
                    entry.oe = port.oe;
                    updated = true;
                    break;
                }
            }
            if (!updated)
            {
                inoutPorts_.push_back(InoutPort{port.name, port.in, port.out, port.oe});
            }
        }
        recomputePortFlags();
    }

    void GraphStore::bindInoutPort(std::vector<InoutPort> &ports, std::string_view name, ValueId in,
                                     ValueId out, ValueId oe, std::string_view context)
    {
        if (name.empty())
        {
            throw std::runtime_error(std::string(context) + " name is empty");
        }
        const std::size_t inIdx = valueIndex(in);
        const std::size_t outIdx = valueIndex(out);
        const std::size_t oeIdx = valueIndex(oe);
        if (!values_[inIdx].alive || !values_[outIdx].alive || !values_[oeIdx].alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        bool updated = false;
        for (auto &port : ports)
        {
            if (port.name == name)
            {
                port.in = in;
                port.out = out;
                port.oe = oe;
                updated = true;
                break;
            }
        }
        if (!updated)
        {
            ports.push_back(InoutPort{std::string(name), in, out, oe});
        }
        recomputePortFlags();
    }

    bool GraphStore::removePort(std::vector<Port> &ports, std::string_view name, std::string_view context)
    {
        if (name.empty())
        {
            throw std::runtime_error(std::string(context) + " name is empty");
        }
        for (auto it = ports.begin(); it != ports.end(); ++it)
        {
            if (it->name == name)
            {
                ports.erase(it);
                recomputePortFlags();
                return true;
            }
        }
        return false;
    }

    bool GraphStore::removeInoutPort(std::vector<InoutPort> &ports, std::string_view name, std::string_view context)
    {
        if (name.empty())
        {
            throw std::runtime_error(std::string(context) + " name is empty");
        }
        for (auto it = ports.begin(); it != ports.end(); ++it)
        {
            if (it->name == name)
            {
                ports.erase(it);
                recomputePortFlags();
                return true;
            }
        }
        return false;
    }

    void GraphStore::bindInputPort(std::string_view name, ValueId value)
    {
        bindPort(inputPorts_, name, value, "Input port");
    }

    void GraphStore::bindOutputPort(std::string_view name, ValueId value)
    {
        bindPort(outputPorts_, name, value, "Output port");
    }

    void GraphStore::bindInoutPort(std::string_view name, ValueId in, ValueId out, ValueId oe)
    {
        bindInoutPort(inoutPorts_, name, in, out, oe, "Inout port");
    }

    bool GraphStore::removeInputPort(std::string_view name)
    {
        return removePort(inputPorts_, name, "Input port");
    }

    bool GraphStore::removeOutputPort(std::string_view name)
    {
        return removePort(outputPorts_, name, "Output port");
    }

    bool GraphStore::removeInoutPort(std::string_view name)
    {
        return removeInoutPort(inoutPorts_, name, "Inout port");
    }

    void GraphStore::setAttr(OperationId op, std::string_view key, AttributeValue value)
    {
        setAttrView(op, key, AttrValueView(&value));
    }

    void GraphStore::setAttrView(OperationId op, std::string_view key, AttrValueView value)
    {
        if (!value.valid()) throw std::invalid_argument("invalid attribute value view");
        if ((value.kind() == AttrValueKind::Double && !std::isfinite(value.asDouble())) ||
            (value.kind() == AttrValueKind::DoubleList &&
             std::any_of(value.asDoubleList().begin(), value.asDoubleList().end(),
                         [](double item) { return !std::isfinite(item); })))
            throw std::runtime_error("Attribute value must be JSON-serializable");
        const std::size_t opIdx = opIndex(op);
        if (!operations_[opIdx].alive) throw std::runtime_error("OperationId refers to erased operation");
        if (detail::graphProfileEnabled()) {
            uint64_t bytes = 0;
            switch (value.kind()) {
            case AttrValueKind::Bool: bytes = sizeof(bool); break;
            case AttrValueKind::Int: bytes = sizeof(int64_t); break;
            case AttrValueKind::Double: bytes = sizeof(double); break;
            case AttrValueKind::String: bytes = value.asString().size(); break;
            case AttrValueKind::BoolList: bytes = value.asBoolList().size(); break;
            case AttrValueKind::IntList: bytes = value.asIntList().size_bytes(); break;
            case AttrValueKind::DoubleList: bytes = value.asDoubleList().size_bytes(); break;
            case AttrValueKind::StringList: for (const auto item : value.asStringList()) bytes += item.size(); break;
            }
            profileCounters.attributeWrites.fetch_add(1, std::memory_order_relaxed);
            profileCounters.attributeBytes.fetch_add(key.size() + bytes, std::memory_order_relaxed);
        }
        const RecordId record = internAttribute(key, value);
        setAttrRecord(opIdx, key, record);
    }

    void GraphStore::setAttrRecord(std::size_t opIdx, std::string_view key, RecordId record)
    {
        auto& attrs = operations_[opIdx].attrs;
        const auto it = std::lower_bound(attrs.begin(), attrs.end(), key,
            [&](RecordId attr, std::string_view name) { return string(attribute(attr).key) < name; });
        const auto index = attrs.empty() ? 0 : static_cast<std::size_t>(it - attrs.begin());
        if (index < attrs.size() && string(attribute(attrs[index]).key) == key)
            replaceAttribute(attrs[index], record);
        else
            attrs.insert(attrs.empty() ? attrs.begin() : attrs.begin() + index, record);
    }

    void GraphStore::setSingletonStringListAttr(OperationId op, std::string_view key, std::string_view value)
    {
        const auto index = opIndex(op);
        if (!operations_[index].alive) throw std::runtime_error("OperationId refers to erased operation");
        const auto interned = internString(value);
        setAttrRecord(index, key, internStringListAttribute(key, std::span(&interned, 1)));
        if (detail::graphProfileEnabled()) {
            profileCounters.attributeWrites.fetch_add(1, std::memory_order_relaxed);
            profileCounters.attributeBytes.fetch_add(key.size() + value.size(), std::memory_order_relaxed);
        }
    }

    void GraphStore::setSingletonIntListAttr(OperationId op, std::string_view key, int64_t value)
    {
        const auto index = opIndex(op);
        if (!operations_[index].alive) throw std::runtime_error("OperationId refers to erased operation");
        setAttrRecord(index, key, internIntListAttribute(key, std::span(&value, 1)));
        if (detail::graphProfileEnabled()) {
            profileCounters.attributeWrites.fetch_add(1, std::memory_order_relaxed);
            profileCounters.attributeBytes.fetch_add(key.size() + sizeof(value), std::memory_order_relaxed);
        }
    }

    void GraphStore::setOpKind(OperationId op, OperationKind kind)
    {
        const std::size_t opIdx = opIndex(op);
        if (!operations_[opIdx].alive)
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }
        operations_.kind_.writableAt(opIdx) = kind;
    }

    bool GraphStore::eraseAttr(OperationId op, std::string_view key)
    {
        const std::size_t opIdx = opIndex(op);
        if (!operations_.alive_[opIdx])
        {
            return false;
        }
        auto &attrs = operations_.attrs_[opIdx];
        for (auto it = attrs.begin(); it != attrs.end(); ++it)
        {
            if (string(attrKeys_[*it]) == key)
            {
                attrs.erase(it);
                return true;
            }
        }
        return false;
    }

    void GraphStore::setValueSrcLoc(ValueId value, SrcLoc loc)
    {
        setValueSrcLocView(value, SrcLocView(loc));
    }

    void GraphStore::setValueSrcLocView(ValueId value, SrcLocView loc)
    {
        const std::size_t valIdx = valueIndex(value);
        if (!values_[valIdx].alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        if (detail::graphProfileEnabled()) {
            profileCounters.srcLocWrites.fetch_add(1, std::memory_order_relaxed);
            profileCounters.srcLocBytes.fetch_add(srcLocBytes(loc), std::memory_order_relaxed);
        }
        values_[valIdx].srcLoc = internSrcLocView(loc);
    }

    void GraphStore::setValueShape(ValueId value, std::span<const int64_t> shape)
    {
        const std::size_t valIdx = valueIndex(value);
        auto data = values_[valIdx];
        if (!data.alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        if (!data.shape.empty())
        {
            throw std::runtime_error("Value shape is already set");
        }
        validateValueShape(data.width, data.type, shape, "Value");
        data.shape.set(shape);
    }

    void GraphStore::setOpSrcLoc(OperationId op, SrcLoc loc)
    {
        setOpSrcLocView(op, SrcLocView(loc));
    }

    void GraphStore::setOpSrcLocView(OperationId op, SrcLocView loc)
    {
        const std::size_t opIdx = opIndex(op);
        if (!operations_[opIdx].alive)
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }
        if (detail::graphProfileEnabled()) {
            profileCounters.srcLocWrites.fetch_add(1, std::memory_order_relaxed);
            profileCounters.srcLocBytes.fetch_add(srcLocBytes(loc), std::memory_order_relaxed);
        }
        operations_[opIdx].srcLoc = internSrcLocView(loc);
    }

    void GraphStore::setOpAndValueSrcLocView(OperationId op, ValueId value, SrcLocView loc)
    {
        const std::size_t opIdx = opIndex(op);
        if (!operations_[opIdx].alive)
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }
        const std::size_t valIdx = valueIndex(value);
        if (!values_[valIdx].alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        if (detail::graphProfileEnabled()) {
            profileCounters.srcLocWrites.fetch_add(2, std::memory_order_relaxed);
            profileCounters.srcLocBytes.fetch_add(2 * srcLocBytes(loc), std::memory_order_relaxed);
        }
        const RecordId record = internSrcLocView(loc);
        operations_[opIdx].srcLoc = record;
        values_[valIdx].srcLoc = record;
    }

    void GraphStore::setOpSymbol(OperationId op, SymbolId sym)
    {
        validateSymbol(sym, "Operation");
        const std::size_t opIdx = opIndex(op);
        if (!operations_[opIdx].alive)
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }
        const SymbolId old = operations_[opIdx].symbol;
        if (old == sym)
        {
            return;
        }
        if (symbolBinding(sym))
        {
            throw std::runtime_error("Operation symbol already bound to value or operation");
        }
        if (old.valid())
        {
            unbindSymbol(old, SymbolKind::kOperation, static_cast<uint32_t>(opIdx + 1));
        }
        bindSymbol(sym, SymbolKind::kOperation, static_cast<uint32_t>(opIdx + 1), "Operation");
        operations_[opIdx].symbol = sym;
    }

    void GraphStore::setValueSymbol(ValueId value, SymbolId sym)
    {
        validateSymbol(sym, "Value");
        const std::size_t valIdx = valueIndex(value);
        if (!values_[valIdx].alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        const SymbolId old = values_[valIdx].symbol;
        if (old == sym)
        {
            return;
        }
        if (symbolBinding(sym))
        {
            throw std::runtime_error("Value symbol already bound to value or operation");
        }
        if (old.valid())
        {
            unbindSymbol(old, SymbolKind::kValue, static_cast<uint32_t>(valIdx + 1));
        }
        bindSymbol(sym, SymbolKind::kValue, static_cast<uint32_t>(valIdx + 1), "Value");
        values_[valIdx].symbol = sym;
    }

    void GraphStore::clearOpSymbol(OperationId op)
    {
        throw std::runtime_error("Clearing operation symbol is not allowed");
    }

    void GraphStore::clearValueSymbol(ValueId value)
    {
        throw std::runtime_error("Clearing value symbol is not allowed");
    }

    void GraphStore::invalidIndex(ValueId value) const
    {
        value.assertGraph(graphId_);
        throw std::runtime_error("ValueId out of range");
    }

    void GraphStore::invalidIndex(OperationId op) const
    {
        op.assertGraph(graphId_);
        throw std::runtime_error("OperationId out of range");
    }

    void GraphStore::erasedValue() { throw std::runtime_error("ValueId refers to erased value"); }
    void GraphStore::erasedOperation() { throw std::runtime_error("OperationId refers to erased operation"); }

    bool GraphStore::valueAlive(ValueId value) const
    {
        return values_.alive_[valueIndex(value)];
    }

    bool GraphStore::opAlive(OperationId op) const
    {
        return operations_.alive_[opIndex(op)];
    }

    std::size_t GraphStore::countValueUses(ValueId value, std::optional<OperationId> skipOp) const
    {
        const std::size_t valIdx = valueIndex(value);
        if (!skipOp)
        {
            return valueUsers_[valIdx].size();
        }
        skipOp->assertGraph(graphId_);
        std::size_t count = 0;
        for (const auto &user : valueUsers_[valIdx])
        {
            if (user.operation != *skipOp)
            {
                ++count;
            }
        }
        return count;
    }

    void GraphStore::addValueUser(ValueId value, OperationId op, std::size_t operandIndex)
    {
        const std::size_t valIdx = valueIndex(value);
        if (!values_.alive_[valIdx])
        {
            throw std::runtime_error("ValueId refers to erased value");
        }
        auto& indices = operations_.operandUseIndices_[opIndex(op)];
        if (indices.size() <= operandIndex) indices.resize(operandIndex + 1);
        indices[operandIndex] = valueUsers_[valIdx].size();
        valueUsers_[valIdx].push_back(ValueUser{op, static_cast<uint32_t>(operandIndex)});
    }

    void GraphStore::removeValueUser(ValueId value, OperationId op, std::size_t operandIndex)
    {
        const std::size_t valIdx = valueIndex(value);
        auto &users = valueUsers_[valIdx];
        const auto& indices = operations_.operandUseIndices_[opIndex(op)];
        if (operandIndex < indices.size())
        {
            const std::size_t i = indices[operandIndex];
            if (i < users.size() && users[i].operation == op && users[i].operandIndex == operandIndex)
            {
                if (i + 1 == users.size()) {
                    users.pop_back();
                    return;
                }
                const ValueUser moved = users.back();
                users[i] = moved;
                operations_.operandUseIndices_[opIndex(moved.operation)][moved.operandIndex] = i;
                users.pop_back();
                return;
            }
        }
        throw std::runtime_error("Value use-list out of sync while removing user");
    }

    void GraphStore::removeOpUses(OperationId op, std::span<const ValueId> operands)
    {
        for (std::size_t operandIndex = 0; operandIndex < operands.size(); ++operandIndex)
        {
            removeValueUser(operands[operandIndex], op, operandIndex);
        }
        operations_.operandUseIndices_[opIndex(op)].clear();
    }

    void GraphStore::addOpUses(OperationId op, std::span<const ValueId> operands)
    {
        for (std::size_t operandIndex = 0; operandIndex < operands.size(); ++operandIndex)
        {
            addValueUser(operands[operandIndex], op, operandIndex);
        }
    }

    void GraphStore::replaceAllUsesInternal(ValueId from, ValueId to, std::optional<OperationId> skipOp)
    {
        if (from == to)
        {
            return;
        }
        const std::size_t fromIdx = valueIndex(from);
        const std::size_t toIdx = valueIndex(to);
        if (!values_.alive_[fromIdx] || !values_.alive_[toIdx])
        {
            throw std::runtime_error("replaceAllUses requires live values");
        }
        if (skipOp)
        {
            skipOp->assertGraph(graphId_);
        }

        auto& source = valueUsers_[fromIdx];
        if (source.empty()) return;
        auto& destination = valueUsers_[toIdx];
        const std::size_t required = destination.size() + source.size();
        if (required > destination.capacity())
        {
            // Repeated aliases often converge on one clock, enable or constant.
            // Exact-size reserves copy its complete use-list on every merge.
            destination.reserve(std::max(required, destination.capacity() * 2));
        }

        // Reserve before borrowing the source: both slices can share an arena.
        // The skip case refills the source, so it still needs a snapshot.
        std::vector<ValueUser> saved;
        std::span<const ValueUser> users = source;
        if (skipOp || fromIdx == toIdx) {
            saved.assign(users.begin(), users.end());
            users = saved;
            source.clear();
        }
        for (const auto &user : users)
        {
            if (skipOp && user.operation == *skipOp)
            {
                addValueUser(from, user.operation, user.operandIndex);
                continue;
            }
            const std::size_t opIdx = opIndex(user.operation);
            if (!operations_.alive_[opIdx])
            {
                continue;
            }
            auto &operands = operations_.operands_[opIdx];
            if (user.operandIndex >= operands.size())
            {
                throw std::runtime_error("Value use-list out of sync with operands");
            }
            if (operands[user.operandIndex] != from)
            {
                throw std::runtime_error("Value use-list out of sync with operands");
            }
            operands[user.operandIndex] = to;
            addValueUser(to, user.operation, user.operandIndex);
        }
        if (saved.empty()) source.clear();
    }

    void GraphStore::recomputePortFlags()
    {
        std::ranges::fill(values_.isInput_, 0);
        std::ranges::fill(values_.isOutput_, 0);
        std::ranges::fill(values_.isInout_, 0);
        for (const auto &port : inputPorts_)
        {
            const std::size_t valIdx = valueIndex(port.value);
            if (!values_.alive_[valIdx])
            {
                throw std::runtime_error("Input port references erased value");
            }
            values_.isInput_[valIdx] = true;
        }
        for (const auto &port : outputPorts_)
        {
            const std::size_t valIdx = valueIndex(port.value);
            if (!values_.alive_[valIdx])
            {
                throw std::runtime_error("Output port references erased value");
            }
            values_.isOutput_[valIdx] = true;
        }
        for (const auto &port : inoutPorts_)
        {
            auto markInout = [&](ValueId value)
            {
                const std::size_t valIdx = valueIndex(value);
                if (!values_.alive_[valIdx])
                {
                    throw std::runtime_error("Inout port references erased value");
                }
                if (values_.isInput_[valIdx] || values_.isOutput_[valIdx])
                {
                    throw std::runtime_error("Inout port references value bound as input/output");
                }
                values_.isInout_[valIdx] = true;
            };
            markInout(port.in);
            markInout(port.out);
            markInout(port.oe);
        }
    }

    void GraphStore::validateSymbol(SymbolId sym, std::string_view context) const
    {
        if (!sym.valid())
        {
            throw std::runtime_error(std::string(context) + " symbol is invalid");
        }
        if (symbols_ && !symbols_->valid(sym))
        {
            throw std::runtime_error(std::string(context) + " symbol is not in the symbol table");
        }
    }

    const GraphStore::SymbolBinding* GraphStore::symbolBinding(SymbolId symbol) const noexcept
    {
        if (symbols_) {
            const auto row = std::size_t(symbol.value) - 1;
            return row < symbolIndex_.size() && symbolIndex_[row].index ? &symbolIndex_[row] : nullptr;
        }
        const auto found = sparseSymbols_.find(symbol.value);
        return found == sparseSymbols_.end() ? nullptr : &found->second;
    }

    void GraphStore::bindSymbol(SymbolId sym, SymbolKind kind, uint32_t index, std::string_view context)
    {
        if (!sym.valid())
        {
            throw std::runtime_error(std::string(context) + " symbol is invalid");
        }
        if (const auto* previous = symbolBinding(sym))
        {
            if (previous->kind == kind && previous->index == index)
            {
                return;
            }
            const char *owner = previous->kind == SymbolKind::kValue ? "value" : "operation";
            std::string message = std::string(context) + " symbol already bound to " + owner;
            if (symbols_ && symbols_->valid(sym))
            {
                std::string_view symbolText = symbols_->text(sym);
                if (!symbolText.empty())
                {
                    message.append(": ");
                    message.append(symbolText);
                }
            }
            throw std::runtime_error(message);
        }
        if (symbols_) {
            if (symbolIndex_.size() < sym.value) symbolIndex_.resize(sym.value);
            symbolIndex_[sym.value - 1] = {kind, index};
        } else {
            sparseSymbols_.emplace(sym.value, SymbolBinding{kind, index});
        }
    }

    void GraphStore::unbindSymbol(SymbolId sym, SymbolKind kind, uint32_t index)
    {
        if (!sym.valid())
        {
            return;
        }
        const auto* previous = symbolBinding(sym);
        if (!previous)
        {
            throw std::runtime_error("Symbol binding missing during unbind");
        }
        if (previous->kind != kind || previous->index != index)
        {
            throw std::runtime_error("Symbol binding mismatch during unbind");
        }
        if (symbols_) symbolIndex_[sym.value - 1] = {};
        else sparseSymbols_.erase(sym.value);
    }

    namespace {
        uint64_t nextDesignInstance() noexcept
        {
            static std::atomic<uint64_t> next{1};
            return next.fetch_add(1, std::memory_order_relaxed);
        }
    }

    Design::Design() : instanceId_(nextDesignInstance()) {}

    Design::ParallelMutationScope::ParallelMutationScope(Design& design) : design_(design) {
        if (design_.deferGraphRevisions_)
            throw std::logic_error("Parallel graph mutation scopes cannot be nested");
        ++design_.revision_;
        design_.deferGraphRevisions_ = true;
    }

    Design::ParallelMutationScope::~ParallelMutationScope() noexcept {
        design_.deferGraphRevisions_ = false;
        ++design_.revision_;
    }

    Design::ParallelMutationScope Design::parallelGraphMutation() {
        return ParallelMutationScope(*this);
    }

    Design::Design(Design &&other) noexcept
    {
        *this = std::move(other);
    }

    Design &Design::operator=(Design &&other) noexcept
    {
        if (this != &other)
        {
            instanceId_ = nextDesignInstance();
            ++revision_;
            other.instanceId_ = nextDesignInstance();
            ++other.revision_;
            graphs_ = std::move(other.graphs_);
            graphAliasBySymbol_ = std::move(other.graphAliasBySymbol_);
            graphOrder_ = std::move(other.graphOrder_);
            topGraphs_ = std::move(other.topGraphs_);
            declaredSymbols_ = std::move(other.declaredSymbols_);
            declaredSymbolSet_ = std::move(other.declaredSymbolSet_);
            designSymbols_ = std::move(other.designSymbols_);
            resetGraphOwners();

            other.graphAliasBySymbol_.clear();
            other.graphOrder_.clear();
            other.topGraphs_.clear();
            other.declaredSymbols_.clear();
            other.declaredSymbolSet_.clear();
        }
        return *this;
    }

    void Design::resetGraphOwners()
    {
        for (auto &entry : graphs_)
        {
            if (entry.second)
            {
                entry.second->owner_ = this;
            }
        }
    }

    namespace
    {

        template <class... Ts>
        struct Overloaded : Ts...
        {
            using Ts::operator()...;
        };
        template <class... Ts>
        Overloaded(Ts...) -> Overloaded<Ts...>;

        void writeAttributeValue(slang::JsonWriter &writer, const AttributeValue &value)
        {
            if (!detail::attributeValueIsJsonSerializable(value))
            {
                throw std::runtime_error("Attribute value is not JSON serializable");
            }
            std::visit(
                Overloaded{
                    [&](bool v)
                    {
                        writer.writeProperty("t");
                        writer.writeValue(std::string_view("bool"));
                        writer.writeProperty("v");
                        writer.writeValue(v);
                    },
                    [&](int64_t v)
                    {
                        writer.writeProperty("t");
                        writer.writeValue(std::string_view("int"));
                        writer.writeProperty("v");
                        writer.writeValue(v);
                    },
                    [&](double v)
                    {
                        writer.writeProperty("t");
                        writer.writeValue(std::string_view("double"));
                        writer.writeProperty("v");
                        writer.writeValue(v);
                    },
                    [&](const std::string &v)
                    {
                        writer.writeProperty("t");
                        writer.writeValue(std::string_view("string"));
                        writer.writeProperty("v");
                        writer.writeValue(v);
                    },
                    [&](const std::vector<bool> &arr)
                    {
                        writer.writeProperty("t");
                        writer.writeValue(std::string_view("bool[]"));
                        writer.writeProperty("vs");
                        writer.startArray();
                        for (bool entry : arr)
                        {
                            writer.writeValue(entry);
                        }
                        writer.endArray();
                    },
                    [&](const std::vector<int64_t> &arr)
                    {
                        writer.writeProperty("t");
                        writer.writeValue(std::string_view("int[]"));
                        writer.writeProperty("vs");
                        writer.startArray();
                        for (int64_t entry : arr)
                        {
                            writer.writeValue(entry);
                        }
                        writer.endArray();
                    },
                    [&](const std::vector<double> &arr)
                    {
                        writer.writeProperty("t");
                        writer.writeValue(std::string_view("double[]"));
                        writer.writeProperty("vs");
                        writer.startArray();
                        for (double entry : arr)
                        {
                            writer.writeValue(entry);
                        }
                        writer.endArray();
                    },
                    [&](const std::vector<std::string> &arr)
                    {
                        writer.writeProperty("t");
                        writer.writeValue(std::string_view("string[]"));
                        writer.writeProperty("vs");
                        writer.startArray();
                        for (const auto &entry : arr)
                        {
                            writer.writeValue(entry);
                        }
                        writer.endArray();
                    }},
                value);
        }

        void writeSrcLoc(slang::JsonWriter &writer, const std::optional<SrcLoc> &srcLoc)
        {
            if (!srcLoc)
            {
                return;
            }
            if (srcLoc->file.empty() && srcLoc->line == 0 && srcLoc->column == 0 &&
                srcLoc->endLine == 0 && srcLoc->endColumn == 0 &&
                srcLoc->origin.empty() && srcLoc->pass.empty() && srcLoc->note.empty())
            {
                return;
            }
            writer.writeProperty("loc");
            writer.startObject();
            if (!srcLoc->file.empty())
            {
                writer.writeProperty("file");
                writer.writeValue(srcLoc->file);
            }
            if (srcLoc->line != 0)
            {
                writer.writeProperty("line");
                writer.writeValue(static_cast<int64_t>(srcLoc->line));
            }
            if (srcLoc->column != 0)
            {
                writer.writeProperty("col");
                writer.writeValue(static_cast<int64_t>(srcLoc->column));
            }
            if (srcLoc->endLine != 0)
            {
                writer.writeProperty("endLine");
                writer.writeValue(static_cast<int64_t>(srcLoc->endLine));
            }
            if (srcLoc->endColumn != 0)
            {
                writer.writeProperty("endCol");
                writer.writeValue(static_cast<int64_t>(srcLoc->endColumn));
            }
            if (!srcLoc->origin.empty())
            {
                writer.writeProperty("origin");
                writer.writeValue(srcLoc->origin);
            }
            if (!srcLoc->pass.empty())
            {
                writer.writeProperty("pass");
                writer.writeValue(srcLoc->pass);
            }
            if (!srcLoc->note.empty())
            {
                writer.writeProperty("note");
                writer.writeValue(srcLoc->note);
            }
            writer.endObject();
        }

    } // namespace

    std::string_view toString(OperationKind kind) noexcept
    {
        const auto* definition = findOpDefinition(kind);
        return definition ? definition->name : "<unknown>";
    }

    std::optional<OperationKind> parseOperationKind(std::string_view text) noexcept
    {
        return findDialectOperation(text);
    }

    std::string_view toString(ValueType type) noexcept
    {
        switch (type)
        {
        case ValueType::Logic:
            return "logic";
        case ValueType::Real:
            return "real";
        case ValueType::String:
            return "string";
        default:
            return "<unknown>";
        }
    }

    std::optional<ValueType> parseValueType(std::string_view text) noexcept
    {
        if (text == "logic")
        {
            return ValueType::Logic;
        }
        if (text == "real")
        {
            return ValueType::Real;
        }
        if (text == "string")
        {
            return ValueType::String;
        }
        return std::nullopt;
    }

    std::string_view toString(LogicDomain domain) noexcept
    {
        switch (domain)
        {
        case LogicDomain::TwoState: return "2state";
        case LogicDomain::FourState: return "4state";
        }
        return "<unknown>";
    }

    std::optional<LogicDomain> parseLogicDomain(std::string_view text) noexcept
    {
        if (text == "2state") return LogicDomain::TwoState;
        if (text == "4state") return LogicDomain::FourState;
        return std::nullopt;
    }

    void LogicalType::validate() const
    {
        (void)leafWidth();
    }

    int32_t LogicalType::leafWidth() const
    {
        if (kind != ValueType::Logic && kind != ValueType::Real && kind != ValueType::String)
            throw std::invalid_argument("Unknown logical value kind");
        if (domain != LogicDomain::TwoState && domain != LogicDomain::FourState)
            throw std::invalid_argument("Unknown logical domain");
        if (kind == ValueType::Logic && width <= 0)
            throw std::invalid_argument("Logic width must be positive");
        const auto count = validateValueShape(width, kind, shape, "LogicalType");
        const auto bits = kind == ValueType::Logic ? width / count : 1;
        if (bits > std::numeric_limits<int32_t>::max())
            throw std::invalid_argument("LogicalType leaf width exceeds int32 range");
        return static_cast<int32_t>(bits);
    }

    LogicalType LogicalType::normalized() const
    {
        validate();
        LogicalType result = *this;
        if (kind != ValueType::Logic)
        {
            result.width = 1;
            result.isSigned = false;
            result.domain = LogicDomain::FourState;
        }
        return result;
    }

    int32_t LogicalType::valueWidth() const
    {
        if (!std::in_range<int32_t>(width))
            throw std::invalid_argument("SSA value width exceeds int32 range");
        return static_cast<int32_t>(width);
    }


    LogicalType Graph::valueLogicalType(ValueId value) const
    {
        const auto row = store_->valueIndex(value);
        const auto& values = store_->values_;
        if (!values.alive_[row]) throw std::runtime_error("ValueId refers to erased value");
        const auto shape = values.pools_->shapes.shape(values.shape_[row]);
        return {values.type_[row], values.width_[row], values.isSigned_[row] != 0, values.domain_[row],
                {shape.begin(), shape.end()}};
    }

    void Graph::setValueLogicalType(ValueId value, const LogicalType& type)
    {
        const LogicalType logical = type.normalized();
        GraphStore& builder = mutableStore();
        const auto index = builder.valueIndex(value);
        if (!builder.values_.alive_[index]) throw std::runtime_error("Cannot type an erased value");
        builder.values_.width_.writableAt(index) = logical.valueWidth();
        builder.values_.isSigned_.writableAt(index) = logical.isSigned;
        builder.values_.type_.writableAt(index) = logical.kind;
        builder.values_.domain_.writableAt(index) = logical.domain;
        builder.values_[index].shape = logical.shape;
    }

    Value::Value(ValueId id, SymbolId symbol, std::string symbolText, int32_t width, bool isSigned,
                 ValueType type, LogicDomain domain, std::vector<int64_t> shape, bool isInput, bool isOutput, bool isInout,
                 OperationId definingOp, std::span<const ValueUser> users,
                 std::optional<SrcLoc> srcLoc, const Graph *owner, bool usersLoaded)
        : id_(id),
          symbol_(symbol),
          symbolText_(std::move(symbolText)),
          width_(width),
          isSigned_(isSigned),
          type_(type),
          domain_(domain),
          shape_(std::move(shape)),
          isInput_(isInput),
          isOutput_(isOutput),
          isInout_(isInout),
          definingOp_(definingOp),
          usersLoaded_(usersLoaded),
          owner_(owner),
          srcLoc_(std::move(srcLoc))
    {
        if (usersLoaded_)
        {
            users_.assign(users);
        }
    }

    std::span<const ValueUser> Value::users() const noexcept
    {
        if (!usersLoaded_)
        {
            if (owner_ != nullptr)
            {
                users_.assign(owner_->valueUsersSpan(id_));
            }
            usersLoaded_ = true;
        }
        return users_.span();
    }

    Operation::Operation(OperationId id, OperationKind kind, SymbolId symbol, std::string symbolText,
                         std::vector<ValueId> operands, std::vector<ValueId> results,
                         std::vector<AttrKV> attrs, std::optional<SrcLoc> srcLoc)
        : id_(id),
          kind_(kind),
          symbol_(symbol),
          symbolText_(std::move(symbolText)),
          operands_(std::move(operands)),
          results_(std::move(results)),
          attrs_(std::move(attrs)),
          srcLoc_(std::move(srcLoc))
    {
    }

    std::optional<AttributeValue> Operation::attr(std::string_view key) const
    {
        for (const auto &entry : attrs_)
        {
            if (entry.key == key)
            {
                return entry.value;
            }
        }
        return std::nullopt;
    }

    Graph::Graph(Design& owner, std::string symbol, GraphId graphId)
        : owner_(&owner), symbol_(std::move(symbol)), graphId_(graphId),
          store_(std::make_shared<GraphStore>(symbols_, graphId))
    {
        if (symbol_.empty()) throw std::invalid_argument("Graph symbol must not be empty");
        if (!graphId_.valid()) throw std::invalid_argument("GraphId must be valid");
    }

    Graph::MutationCheckpoint::MutationCheckpoint(Graph& graph, bool enabled)
    {
        if (!enabled) return;
        auto original = std::make_unique<Graph>(*graph.owner_, graph.symbol_, graph.graphId_);
        graph.copyMutableContentsTo(*original);
        graph.swapMutableContents(*original);
        graph_ = &graph;
        original_ = std::move(original);
    }

    Graph::MutationCheckpoint::MutationCheckpoint(MutationCheckpoint&& other) noexcept
        : graph_(std::exchange(other.graph_, nullptr)), original_(std::move(other.original_))
    {
    }

    Graph::MutationCheckpoint::~MutationCheckpoint() noexcept
    {
        if (!original_) return;
        graph_->swapMutableContents(*original_);
        graph_->owner_->touch();
    }

    void Graph::MutationCheckpoint::commit() noexcept
    {
        original_.reset();
        graph_ = nullptr;
    }

    Graph::MutationCheckpoint Graph::checkpointMutation(bool enabled)
    {
        return MutationCheckpoint(*this, enabled);
    }

    void Graph::copyMutableContentsTo(Graph& clone) const
    {
        // Retain immutable text bytes, but build independent indexes and tails.
        // Every string and payload record keeps its original numeric identity.
        (void)clone.symbols_.stringPool_->retain(*symbols_.stringPool_);
        clone.symbols_.symbolsByStringId_ = symbols_.symbolsByStringId_;
        clone.symbols_.textById_ = symbols_.textById_;
        const auto& source = *store_;
        auto& target = *clone.store_;
        target.srcLocSlots_ = source.srcLocSlots_;
        target.srcLocIds_ = source.srcLocIds_;
        target.attrKeys_ = source.attrKeys_;
        target.attrTags_ = source.attrTags_;
        target.attrPayloads_ = source.attrPayloads_;
        target.srcLocs_ = source.srcLocs_;
        // PayloadPool segments are immutable after sharing; append starts a
        // separate tail. Their existing scalar buffers need no second copy.
        target.int64Payload_ = source.int64Payload_;
        target.doublePayload_ = source.doublePayload_;
        target.bitPayload_ = source.bitPayload_;
        target.stringListPayload_ = source.stringListPayload_;

        const auto& fromPools = *source.topology_;
        auto& toPools = *target.topology_;
        toPools.operands = fromPools.operands;
        toPools.results = fromPools.results;
        toPools.operandUseIndices = fromPools.operandUseIndices;
        toPools.users = fromPools.users;
        toPools.shapes = fromPools.shapes;
        toPools.attrs = fromPools.attrs;
        toPools.semantics = fromPools.semantics;
        toPools.semanticLists = fromPools.semanticLists;
        toPools.semanticListIds = fromPools.semanticListIds;
        toPools.semanticHashNext = fromPools.semanticHashNext;
        toPools.mutableOpSemanticBlocks = fromPools.mutableOpSemanticBlocks;
        std::unordered_map<const std::vector<ValueId>*, std::vector<ValueId>*> edgePools{
            {&fromPools.operands, &toPools.operands}, {&fromPools.results, &toPools.results}};
        toPools.retainedEdges.reserve(fromPools.retainedEdges.size());
        for (const auto& edges : fromPools.retainedEdges) {
            if (!edges) {
                toPools.retainedEdges.push_back(nullptr);
                continue;
            }
            auto copy = std::make_unique<std::vector<ValueId>>(*edges);
            edgePools.emplace(edges.get(), copy.get());
            toPools.retainedEdges.push_back(std::move(copy));
        }
        const auto copyColumn = [](const auto& from, auto& to) {
            to.resize(from.size());
            for (std::size_t i = 0; i < from.size(); ++i) to[i] = from[i];
        };
        auto& fromValues = source.values_;
        auto& toValues = target.values_;
        toValues.symbol_ = fromValues.symbol_;
        copyColumn(fromValues.width_, toValues.width_);
        copyColumn(fromValues.isSigned_, toValues.isSigned_);
        copyColumn(fromValues.type_, toValues.type_);
        copyColumn(fromValues.domain_, toValues.domain_);
        toValues.shape_ = fromValues.shape_;
        toValues.isInput_ = fromValues.isInput_;
        toValues.isOutput_ = fromValues.isOutput_;
        toValues.isInout_ = fromValues.isInout_;
        toValues.definingOp_ = fromValues.definingOp_;
        toValues.srcLoc_ = fromValues.srcLoc_;
        toValues.semantics_ = fromValues.semantics_;
        toValues.alive_ = fromValues.alive_;
        target.valueUsers_.reserve(source.valueUsers_.size());
        for (const auto& users : source.valueUsers_) {
            target.valueUsers_.emplace_back(toPools.users);
            target.valueUsers_.back().bindSlice(toPools.users, users.offset(), users.size());
        }
        const auto& fromOps = source.operations_;
        auto& toOps = target.operations_;
        copyColumn(fromOps.kind_, toOps.kind_);
        toOps.symbol_ = fromOps.symbol_;
        toOps.srcLoc_ = fromOps.srcLoc_;
        toOps.semantics_ = fromOps.semantics_;
        toOps.alive_ = fromOps.alive_;
        const auto copyEdges = [&](const auto& from, auto& to) {
            to.reserve(from.size());
            for (const auto& edges : from) {
                to.emplace_back();
                if (edges.backingPool())
                    to.back().bindSlice(*edgePools.at(edges.backingPool()), edges.offset(), edges.size());
            }
        };
        copyEdges(fromOps.operands_, toOps.operands_);
        copyEdges(fromOps.results_, toOps.results_);
        toOps.operandUseIndices_.reserve(fromOps.operandUseIndices_.size());
        for (const auto& indices : fromOps.operandUseIndices_) {
            toOps.operandUseIndices_.emplace_back(toPools.operandUseIndices);
            toOps.operandUseIndices_.back().bindSlice(toPools.operandUseIndices, indices.offset(), indices.size());
        }
        toOps.attrs_.reserve(fromOps.attrs_.size());
        for (const auto& attrs : fromOps.attrs_) {
            toOps.attrs_.emplace_back(toPools.attrs);
            toOps.attrs_.back().bindSlice(toPools.attrs, attrs.offset(), attrs.size());
        }
        target.liveOperations_ = source.liveOperations_;
        target.liveValues_ = source.liveValues_;
        target.operationsHaveTombstones_ = source.operationsHaveTombstones_;
        target.valuesHaveTombstones_ = source.valuesHaveTombstones_;
        target.inputPorts_ = source.inputPorts_;
        target.outputPorts_ = source.outputPorts_;
        target.inoutPorts_ = source.inoutPorts_;
        target.symbolIndex_ = source.symbolIndex_;
        target.sparseSymbols_ = source.sparseSymbols_;

        clone.metadata_ = metadata_;
        clone.metadataExtension_ = metadataExtension_;
        clone.semanticTree_ = semanticTree_;
        clone.semanticBindings_ = semanticBindings_;
        clone.semanticNodeBitSlices_ = semanticNodeBitSlices_;
        clone.semanticBoundaryUses_ = semanticBoundaryUses_;
        clone.semanticBoundaryIndexMask_ = 0;
        clone.semanticBindingValues_ = semanticBindingValues_;
        clone.semanticBindingOps_ = semanticBindingOps_;
        clone.semanticBindingNodes_ = semanticBindingNodes_;
        clone.semanticBindingIndexValid_ = semanticBindingIndexValid_;
        clone.compacted_ = compacted_;
        clone.srcLocEpoch_ = srcLocEpoch_;
        clone.mutationEpoch_ = mutationEpoch_;
        clone.localCycleProof_ = localCycleProof_;
        clone.preparedFlattenFreeze_ = preparedFlattenFreeze_;
        clone.declaredSymbols_ = declaredSymbols_;
        clone.declaredSymbolSlots_ = declaredSymbolSlots_;
        clone.generateGroups_ = generateGroups_;
        clone.generateGroupsBySymbol_ = generateGroupsBySymbol_;
        clone.nextInternalOpSym_ = nextInternalOpSym_;
        clone.nextInternalValSym_ = nextInternalValSym_;
    }

    void Graph::clearSemanticBoundaryIndexes() noexcept
    {
        semanticBoundaryTargets_.clear();
        semanticBoundarySources_.clear();
        semanticBoundaryValues_.clear();
        semanticBoundaryOperations_.clear();
        semanticBoundaryTargetSlots_.clear();
        semanticBoundarySourceSlots_.clear();
        semanticBoundaryValueSlots_.clear();
        semanticBoundaryOperationSlots_.clear();
        semanticBoundaryIndexMask_ = 0;
    }

    void Graph::swapMutableContents(Graph& other) noexcept
    {
        static_assert(std::is_nothrow_swappable_v<std::optional<SemanticTree>>);
        using std::swap;
        metadata_.swap(other.metadata_);
        metadataExtension_.swap(other.metadataExtension_);
        symbols_.swapStringState(other.symbols_);
        store_.swap(other.store_);
        semanticTree_.swap(other.semanticTree_);
        semanticBindings_.swap(other.semanticBindings_);
        semanticNodeBitSlices_.swap(other.semanticNodeBitSlices_);
        semanticBoundaryUses_.swap(other.semanticBoundaryUses_);
        clearSemanticBoundaryIndexes();
        other.semanticBoundaryIndexMask_ = 0;
        semanticBindingValues_.swap(other.semanticBindingValues_);
        semanticBindingOps_.swap(other.semanticBindingOps_);
        semanticBindingNodes_.swap(other.semanticBindingNodes_);
        swap(semanticBindingIndexValid_, other.semanticBindingIndexValid_);
        swap(compacted_, other.compacted_);
        swap(srcLocEpoch_, other.srcLocEpoch_);
        swap(mutationEpoch_, other.mutationEpoch_);
        swap(localCycleProof_, other.localCycleProof_);
        swap(preparedFlattenFreeze_, other.preparedFlattenFreeze_);
        declaredSymbols_.swap(other.declaredSymbols_);
        declaredSymbolSlots_.swap(other.declaredSymbolSlots_);
        generateGroups_.swap(other.generateGroups_);
        generateGroupsBySymbol_.swap(other.generateGroupsBySymbol_);
        swap(nextInternalOpSym_, other.nextInternalOpSym_);
        swap(nextInternalValSym_, other.nextInternalValSym_);
        store_->symbols_ = &symbols_;
        other.store_->symbols_ = &other.symbols_;
    }

    SemanticTree& Graph::getOrCreateSemanticTree(std::string sourceUnit, std::string circuit,
                                                 std::string module)
    {
        if (semanticTree_) {
            if (semanticTree_->sourceUnit() != sourceUnit || semanticTree_->circuit() != circuit ||
                semanticTree_->pathName(semanticTree_->root()) != module)
                throw std::invalid_argument("Graph SemanticTree identity mismatch");
            return *semanticTree_;
        }
        mutableStore();
        semanticTree_.emplace(std::move(sourceUnit), std::move(circuit), std::move(module));
        return *semanticTree_;
    }

    void Graph::indexSemanticBoundaryUses(uint8_t mask) const
    {
        const auto missing = static_cast<uint8_t>(mask & ~semanticBoundaryIndexMask_);
        if (!missing) return;
        const auto nodeCapacity = semanticTree_ ? semanticTree_->nodeCapacity() : 0;
        if (missing & BoundaryTargetIndex) {
            semanticBoundaryTargets_.clear();
            semanticBoundaryTargets_.resize(nodeCapacity);
        }
        if (missing & BoundarySourceIndex) {
            semanticBoundarySources_.clear();
            semanticBoundarySources_.resize(nodeCapacity);
        }
        if (missing & BoundaryValueIndex) semanticBoundaryValues_.clear();
        if (missing & BoundaryOperationIndex) semanticBoundaryOperations_.clear();
        if (missing & BoundaryTargetIndex)
            semanticBoundaryTargetSlots_.assign(semanticBoundaryUses_.size(), InvalidBoundarySlot);
        if (missing & BoundarySourceIndex)
            semanticBoundarySourceSlots_.assign(semanticBoundaryUses_.size(), InvalidBoundarySlot);
        if (missing & BoundaryValueIndex)
            semanticBoundaryValueSlots_.assign(semanticBoundaryUses_.size(), InvalidBoundarySlot);
        if (missing & BoundaryOperationIndex)
            semanticBoundaryOperationSlots_.assign(semanticBoundaryUses_.size(), InvalidBoundarySlot);
        for (std::size_t index = 0; index < semanticBoundaryUses_.size(); ++index) {
            const auto &use = semanticBoundaryUses_[index];
            if (!use.source || !use.target) continue;
            if (missing & BoundaryTargetIndex)
                appendIndexedRow(semanticBoundaryTargets_, semanticBoundaryTargetSlots_, use.target, index);
            if (missing & BoundarySourceIndex)
                appendIndexedRow(semanticBoundarySources_, semanticBoundarySourceSlots_, use.source, index);
            if ((missing & BoundaryValueIndex) && use.value)
                appendIndexedRow(semanticBoundaryValues_, semanticBoundaryValueSlots_, use.value.index, index);
            if ((missing & BoundaryOperationIndex) && use.user)
                appendIndexedRow(semanticBoundaryOperations_, semanticBoundaryOperationSlots_, use.user.index, index);
        }
        semanticBoundaryIndexMask_ |= missing;
    }

    std::vector<SemanticBoundaryUse> Graph::semanticBoundaryUsesForNode(SemanticId target) const
    {
        indexSemanticBoundaryUses(BoundaryTargetIndex);
        std::vector<SemanticBoundaryUse> result;
        if (target < semanticBoundaryTargets_.size())
            for (const auto index : semanticBoundaryTargets_[target])
                if (semanticBoundaryUses_[index].source && semanticBoundaryUses_[index].target)
                    result.push_back(semanticBoundaryUses_[index]);
        return result;
    }

    std::span<const std::size_t> Graph::semanticBoundaryUseIndicesForNode(SemanticId target) const
    {
        indexSemanticBoundaryUses(BoundaryTargetIndex);
        if (target >= semanticBoundaryTargets_.size()) return {};
        const auto& rows = semanticBoundaryTargets_[target];
        return {rows.data(), rows.size()};
    }

    std::span<const std::size_t> Graph::semanticBoundaryUseIndicesForValue(ValueId value) const
    {
        value.assertGraph(id());
        indexSemanticBoundaryUses(BoundaryValueIndex);
        const auto found = semanticBoundaryValues_.find(value.index);
        if (found == semanticBoundaryValues_.end()) return {};
        return {found->second.data(), found->second.size()};
    }

    std::span<const std::size_t> Graph::semanticBoundaryUseIndicesForSource(SemanticId source) const
    {
        indexSemanticBoundaryUses(BoundarySourceIndex);
        if (source >= semanticBoundarySources_.size()) return {};
        return semanticBoundarySources_[source];
    }

    void Graph::reserveSemanticBoundaryUses(std::size_t count)
    {
        semanticBoundaryUses_.reserve(count);
        semanticBoundaryTargetSlots_.reserve(count);
        if (semanticBoundaryIndexMask_ & BoundarySourceIndex) semanticBoundarySourceSlots_.reserve(count);
        if (semanticBoundaryIndexMask_ & BoundaryValueIndex) semanticBoundaryValueSlots_.reserve(count);
        if (semanticBoundaryIndexMask_ & BoundaryOperationIndex) semanticBoundaryOperationSlots_.reserve(count);
    }

    void Graph::addSemanticBoundaryUse(SemanticBoundaryUse use)
    {
        if (!semanticTree_ || !semanticTree_->contains(use.source) || !semanticTree_->contains(use.target) ||
            use.kind.empty()) throw std::invalid_argument("Semantic boundary refers to an invalid Node");
        if (use.value) { use.value.assertGraph(id()); if (!store_->valueAlive(use.value))
            throw std::invalid_argument("Semantic boundary value is not live"); }
        if (use.user) { use.user.assertGraph(id()); if (!store_->opAlive(use.user))
            throw std::invalid_argument("Semantic boundary user is not live"); }
        indexSemanticBoundaryUses(BoundaryTargetIndex);
        if (use.target < semanticBoundaryTargets_.size()) {
            // Many independent sources can feed a single large sink. Select
            // the shorter posting list without changing insertion order.
            std::span<const std::size_t> candidates = semanticBoundaryTargets_[use.target];
            if (candidates.size() >= 64 && use.user &&
                (candidates.size() >= 256 || (semanticBoundaryIndexMask_ & BoundaryOperationIndex))) {
                // The same source/target pair can carry thousands of different
                // operands. Use the referencing operation to distinguish them.
                indexSemanticBoundaryUses(BoundaryOperationIndex);
                const auto it = semanticBoundaryOperations_.find(use.user.index);
                if (it == semanticBoundaryOperations_.end()) candidates = {};
                else if (it->second.size() < candidates.size()) candidates = it->second;
            }
            if (candidates.size() >= 64 && use.value &&
                (candidates.size() >= 256 || (semanticBoundaryIndexMask_ & BoundaryValueIndex))) {
                const auto values = semanticBoundaryUseIndicesForValue(use.value);
                if (values.size() < candidates.size()) candidates = values;
            }
            if (candidates.size() >= 64) {
                const auto sources = semanticBoundaryUseIndicesForSource(use.source);
                if (sources.size() < candidates.size()) candidates = sources;
            }
            for (const auto row : candidates)
                if (semanticBoundaryUses_[row] == use) return;
        }
        if (semanticExchangeObserver_) semanticExchangeObserver_->touch(use.target, false);
        const auto index = semanticBoundaryUses_.size();
        appendIndexedRow(semanticBoundaryTargets_, semanticBoundaryTargetSlots_, use.target, index);
        if ((semanticBoundaryIndexMask_ & BoundarySourceIndex) != 0)
            appendIndexedRow(semanticBoundarySources_, semanticBoundarySourceSlots_, use.source, index);
        if ((semanticBoundaryIndexMask_ & BoundaryValueIndex) != 0 && use.value)
            appendIndexedRow(semanticBoundaryValues_, semanticBoundaryValueSlots_, use.value.index, index);
        if ((semanticBoundaryIndexMask_ & BoundaryOperationIndex) != 0 && use.user)
            appendIndexedRow(semanticBoundaryOperations_, semanticBoundaryOperationSlots_, use.user.index, index);
        semanticBoundaryUses_.push_back(std::move(use));
    }

    std::vector<SemanticBoundaryUse> Graph::semanticBoundaryUsesForOperation(OperationId operation) const
    {
        operation.assertGraph(id());
        indexSemanticBoundaryUses(BoundaryOperationIndex);
        std::vector<SemanticBoundaryUse> result;
        if (const auto found = semanticBoundaryOperations_.find(operation.index); found != semanticBoundaryOperations_.end())
            for (const auto index : found->second) {
                const auto& use = semanticBoundaryUses_[index];
                if (use.source && use.target && use.user == operation) result.push_back(use);
            }
        return result;
    }

    std::vector<SemanticBoundaryUse> Graph::semanticBoundaryUsesForValue(ValueId value) const
    {
        value.assertGraph(id());
        indexSemanticBoundaryUses(BoundaryValueIndex);
        std::vector<SemanticBoundaryUse> result;
        if (const auto found = semanticBoundaryValues_.find(value.index); found != semanticBoundaryValues_.end())
            for (const auto index : found->second) {
                const auto& use = semanticBoundaryUses_[index];
                if (use.source && use.target && use.value == value) result.push_back(use);
            }
        return result;
    }

    std::vector<SemanticBoundaryUse> Graph::unboundSemanticBoundaryUsesForValue(ValueId value,
                                                                               SemanticId target) const
    {
        if (!target) return {};
        value.assertGraph(id());
        indexSemanticBoundaryUses(BoundaryTargetIndex | BoundaryValueIndex);
        if (target >= semanticBoundaryTargets_.size()) return {};

        slang::SmallVector<std::size_t, 4> matches;
        const auto candidates = semanticBoundaryUseIndicesForValue(value);
        const auto& targets = semanticBoundaryTargets_[target];
        if (candidates.size() <= targets.size()) {
            std::vector<SemanticBoundaryUse> result;
            for (const auto row : candidates) {
                const auto& use = semanticBoundaryUses_[row];
                if (use.source && use.target == target && !use.user) result.push_back(use);
            }
            return result;
        }
        for (const auto row : targets) {
            const auto& use = semanticBoundaryUses_[row];
            if (use.source && use.value == value && !use.user) matches.push_back(row);
        }
        // Match the value lookup's order even after swap-remove in either index.
        std::ranges::sort(matches, {}, [this](std::size_t row) { return semanticBoundaryValueSlots_[row]; });
        std::vector<SemanticBoundaryUse> result;
        result.reserve(matches.size());
        for (const auto row : matches) result.push_back(semanticBoundaryUses_[row]);
        return result;
    }

    void Graph::eraseSemanticBoundaryUse(std::size_t index)
    {
        auto &use = semanticBoundaryUses_.at(index);
        if (!use.source || !use.target) return;
        if (semanticExchangeObserver_) semanticExchangeObserver_->touch(use.target, false);
        if (semanticBoundaryIndexMask_ & BoundaryTargetIndex)
            eraseIndexedRow(semanticBoundaryTargets_, semanticBoundaryTargetSlots_, use.target, index);
        if (semanticBoundaryIndexMask_ & BoundarySourceIndex)
            eraseIndexedRow(semanticBoundarySources_, semanticBoundarySourceSlots_, use.source, index);
        if ((semanticBoundaryIndexMask_ & BoundaryValueIndex) && use.value)
            eraseIndexedRow(semanticBoundaryValues_, semanticBoundaryValueSlots_, use.value.index, index);
        if ((semanticBoundaryIndexMask_ & BoundaryOperationIndex) && use.user)
            eraseIndexedRow(semanticBoundaryOperations_, semanticBoundaryOperationSlots_, use.user.index, index);
        use.source = use.target = 0;
    }

    void Graph::replaceSemanticBoundaryUsesForNode(SemanticId target, std::span<const SemanticBoundaryUse> uses)
    {
        const std::vector<SemanticBoundaryUse> owned(uses.begin(), uses.end());
        indexSemanticBoundaryUses(BoundaryTargetIndex);
        if (target < semanticBoundaryTargets_.size()) {
            const auto indices = semanticBoundaryTargets_[target];
            for (const auto index : indices) eraseSemanticBoundaryUse(index);
        }
        for (auto use : owned) { use.target = target; addSemanticBoundaryUse(std::move(use)); }
    }

    void Graph::replaceSemanticBoundarySource(SemanticId source, SemanticId replacement, ValueId value,
                                             std::span<const SemanticId> targets)
    {
        indexSemanticBoundaryUses(BoundarySourceIndex);
        if (source >= semanticBoundarySources_.size()) return;
        std::vector<SemanticBoundaryUse> replacements;
        const auto indices = semanticBoundarySources_[source];
        for (const auto index : indices) {
            const auto use = semanticBoundaryUses_[index];
            if (!use.source || std::find(targets.begin(), targets.end(), use.target) == targets.end()) continue;
            auto changed = use; changed.source = replacement; changed.value = value;
            changed.user = {}; changed.operandIndex = std::numeric_limits<uint32_t>::max();
            replacements.push_back(std::move(changed));
            eraseSemanticBoundaryUse(index);
        }
        for (auto &use : replacements) addSemanticBoundaryUse(std::move(use));
    }

    void Graph::eraseSemanticBoundaryUses(SemanticId node)
    {
        indexSemanticBoundaryUses(BoundaryTargetIndex | BoundarySourceIndex);
        std::vector<std::size_t> indices;
        if (node < semanticBoundaryTargets_.size())
            indices.insert(indices.end(), semanticBoundaryTargets_[node].begin(), semanticBoundaryTargets_[node].end());
        if (node < semanticBoundarySources_.size())
            indices.insert(indices.end(), semanticBoundarySources_[node].begin(), semanticBoundarySources_[node].end());
        for (const auto index : indices) eraseSemanticBoundaryUse(index);
    }

    void Graph::eraseSemanticBoundaryUses(ValueId value)
    {
        if (semanticBoundaryUses_.empty()) return;
        indexSemanticBoundaryUses(BoundaryValueIndex);
        if (const auto found = semanticBoundaryValues_.find(value.index); found != semanticBoundaryValues_.end()) {
            const auto indices = found->second;
            for (const auto index : indices) eraseSemanticBoundaryUse(index);
        }
    }

    void Graph::eraseSemanticBoundaryUses(OperationId operation)
    {
        if (semanticBoundaryUses_.empty()) return;
        indexSemanticBoundaryUses(BoundaryOperationIndex);
        if (const auto found = semanticBoundaryOperations_.find(operation.index); found != semanticBoundaryOperations_.end()) {
            const auto indices = found->second;
            for (const auto index : indices) eraseSemanticBoundaryUse(index);
        }
    }

    void Graph::redirectSemanticBoundaryValues(ValueId from, ValueId to)
    {
        if (from == to || semanticBoundaryUses_.empty()) return;
        indexSemanticBoundaryUses(BoundaryValueIndex);
        const auto found = semanticBoundaryValues_.find(from.index);
        if (found == semanticBoundaryValues_.end()) return;
        const auto indices = found->second;
        for (const auto index : indices) {
            auto &use = semanticBoundaryUses_[index];
            if (!use.source || use.value != from) continue;
            if (semanticExchangeObserver_) semanticExchangeObserver_->touch(use.target, false);
            eraseIndexedRow(semanticBoundaryValues_, semanticBoundaryValueSlots_, from.index, index);
            use.value = to;
            appendIndexedRow(semanticBoundaryValues_, semanticBoundaryValueSlots_, to.index, index);
        }
    }

    std::string_view toString(SemanticBindingRole role) noexcept
    {
        switch (role) {
        case SemanticBindingRole::Value: return "value";
        case SemanticBindingRole::Predicate: return "predicate";
        case SemanticBindingRole::RegisterCurrent: return "register-current";
        case SemanticBindingRole::RegisterNext: return "register-next";
        case SemanticBindingRole::Clock: return "clock";
        case SemanticBindingRole::Reset: return "reset";
        case SemanticBindingRole::MemoryReadAddress: return "memory-read-address";
        case SemanticBindingRole::MemoryStorage: return "memory-storage";
        case SemanticBindingRole::Effect: return "effect";
        }
        return "unknown";
    }

    std::optional<SemanticBindingRole> parseSemanticBindingRole(std::string_view text) noexcept
    {
        for (const auto role : {SemanticBindingRole::Value, SemanticBindingRole::Predicate,
                SemanticBindingRole::RegisterCurrent, SemanticBindingRole::RegisterNext,
                SemanticBindingRole::Clock, SemanticBindingRole::Reset,
                SemanticBindingRole::MemoryReadAddress, SemanticBindingRole::MemoryStorage,
                SemanticBindingRole::Effect})
            if (toString(role) == text) return role;
        return std::nullopt;
    }

    void Graph::validateSemanticBinding(const SemanticBinding& binding) const
    {
        if (!semanticTree_ || !semanticTree_->contains(binding.semantic))
            throw std::invalid_argument("semantic binding has an invalid source");
        if (binding.sourceWidth < 0 || toString(binding.role) == "unknown")
            throw std::invalid_argument("semantic binding has an invalid type or role");
        if (binding.sourceBitOffset < 0 || binding.sourceBitWidth < -1 ||
            (binding.sourceBitWidth == -1 && binding.sourceBitOffset != 0) ||
            (binding.sourceBitWidth >= 0 &&
             (binding.sourceBitOffset > binding.sourceWidth ||
              binding.sourceBitWidth > binding.sourceWidth - binding.sourceBitOffset)))
            throw std::invalid_argument("semantic binding source bit interval is out of range");
        const bool operationOnly = binding.role == SemanticBindingRole::MemoryStorage ||
                                   binding.role == SemanticBindingRole::Effect;
        const bool emptySource = binding.sourceWidth == 0 ||
            std::find(binding.shape.begin(), binding.shape.end(), 0) != binding.shape.end();
        if (operationOnly && binding.value)
            throw std::invalid_argument("storage/effect semantic binding is operation-only");
        if (binding.value) {
            if (!store_->valueAlive(binding.value))
                throw std::invalid_argument("semantic binding value is not live");
            const bool singleLeaf = binding.shape.empty() ||
                (binding.projection.size() == binding.shape.size() &&
                 std::all_of(binding.projection.begin(), binding.projection.end(),
                     [](int64_t coordinate) { return coordinate >= 0; }));
            if (binding.sourceBitWidth >= 0 && singleLeaf &&
                valueWidth(binding.value) != binding.sourceBitWidth)
                throw std::invalid_argument("semantic binding bit interval differs from physical scalar width");
        } else if (!operationOnly && (!emptySource || binding.operation)) {
            throw std::invalid_argument("only an empty source may have no semantic binding value");
        }
        if (binding.operation && !store_->opAlive(binding.operation))
            throw std::invalid_argument("semantic binding operation is not live");
        if (binding.role == SemanticBindingRole::RegisterNext && !binding.operation)
            throw std::invalid_argument("register-next semantic binding requires an operation context");
        if (binding.role == SemanticBindingRole::Predicate &&
            (binding.sourceWidth != 1 || !binding.shape.empty() || !binding.value ||
             valueWidth(binding.value) != 1))
            throw std::invalid_argument("predicate semantic binding requires a scalar one-bit value");
        if ((binding.role == SemanticBindingRole::Effect ||
             (binding.role == SemanticBindingRole::MemoryStorage && !emptySource)) && !binding.operation)
            throw std::invalid_argument("storage/effect semantic binding requires an operation");
        if (!binding.projection.empty() && binding.projection.size() != binding.shape.size())
            throw std::invalid_argument("semantic binding projection differs from source rank");
        for (std::size_t i = 0; i < binding.shape.size(); ++i) {
            if (binding.shape[i] < 0)
                throw std::invalid_argument("semantic binding has a negative extent");
            if (i < binding.projection.size() &&
                (binding.projection[i] < -1 || binding.projection[i] >= binding.shape[i]))
                throw std::invalid_argument("semantic binding projection is out of range");
        }
        if (!binding.shapeFieldDepths.empty() && binding.shapeFieldDepths.size() != binding.shape.size())
            throw std::invalid_argument("semantic binding field depths do not match source rank");
        if (!std::is_sorted(binding.shapeFieldDepths.begin(), binding.shapeFieldDepths.end()) ||
            (!binding.shapeFieldDepths.empty() && binding.shapeFieldDepths.front() < 0))
            throw std::invalid_argument("semantic binding field depths are invalid");
    }

    void Graph::addSemanticBinding(SemanticBinding binding)
    {
        validateSemanticBinding(binding);
        mutableStore(false);
        const auto index = semanticBindings_.size();
        if (semanticBindingIndexValid_) {
            if (binding.value) semanticBindingValues_[binding.value.index].push_back(index);
            if (binding.operation) semanticBindingOps_[binding.operation.index].push_back(index);
            semanticBindingNodes_[binding.semantic].push_back(index);
        }
        semanticBindings_.push_back(std::move(binding));
    }

    void Graph::validateSemanticBindingEndpoint(const SemanticBinding& binding) const
    {
        validateSemanticBinding(binding);
        const bool singleLeaf = binding.shape.empty() ||
            (binding.projection.size() == binding.shape.size() &&
             std::all_of(binding.projection.begin(), binding.projection.end(),
                 [](int64_t coordinate) { return coordinate >= 0; }));
        if (binding.value && valueShape(binding.value).empty() && singleLeaf) {
            const auto representedWidth = binding.sourceBitWidth < 0 ? binding.sourceWidth : binding.sourceBitWidth;
            if (representedWidth != valueWidth(binding.value))
                throw std::invalid_argument("semantic binding represented source width differs from physical scalar width");
        }
        if (binding.operation) {
            if (const auto* definition = findOpDefinition(opKind(binding.operation))) {
                if (const auto problem = definition->verifySemanticBinding(*this, binding); !problem.empty())
                    throw std::invalid_argument(problem);
            }
        }
    }

    std::vector<std::string> Graph::validateSemanticBindings() const
    {
        std::vector<std::string> errors;
        for (std::size_t row = 0; row < semanticBindings_.size(); ++row) {
            try {
                validateSemanticBindingEndpoint(semanticBindings_[row]);
            } catch (const std::exception& error) {
                errors.push_back("semantic binding " + std::to_string(row) + " (Node " +
                    std::to_string(semanticBindings_[row].semantic) + "): " + error.what());
            }
        }
        return errors;
    }

    void Graph::replaceSemanticBindingsForOperation(OperationId operation,
        std::span<const SemanticBinding> bindings, bool preserveBoundaryUses)
    {
        if (!store_->opAlive(operation))
            throw std::invalid_argument("semantic binding replacement operation is not live");
        // The caller may pass a subspan of our own rows.
        std::vector<SemanticBinding> replacements(bindings.begin(), bindings.end());
        for (const auto& binding : replacements) {
            if (binding.operation != operation)
                throw std::invalid_argument("semantic binding replacement has a different operation");
            if (preserveBoundaryUses) validateSemanticBindingEndpoint(binding);
            else validateSemanticBinding(binding);
        }
        mutableStore(false);
        if (!preserveBoundaryUses) eraseSemanticBoundaryUses(operation);
        indexSemanticBindings();
        while (true) {
            const auto found = semanticBindingOps_.find(operation.index);
            if (found == semanticBindingOps_.end()) break;
            eraseSemanticBinding(found->second.back());
        }
        for (auto& binding : replacements) addSemanticBinding(std::move(binding));
    }

    void Graph::indexSemanticBindings() const
    {
        if (semanticBindingIndexValid_) return;
        semanticBindingValues_.clear();
        semanticBindingOps_.clear();
        semanticBindingNodes_.clear();
        for (std::size_t i = 0; i < semanticBindings_.size(); ++i) {
            const auto& binding = semanticBindings_[i];
            if (binding.value) semanticBindingValues_[binding.value.index].push_back(i);
            if (binding.operation) semanticBindingOps_[binding.operation.index].push_back(i);
            semanticBindingNodes_[binding.semantic].push_back(i);
        }
        semanticBindingIndexValid_ = true;
    }

    std::vector<SemanticBinding> Graph::semanticBindingsForOperation(OperationId operation) const
    {
        operation.assertGraph(id());
        if (semanticBindings_.empty()) return {};
        indexSemanticBindings();
        std::vector<SemanticBinding> result;
        if (const auto found = semanticBindingOps_.find(operation.index); found != semanticBindingOps_.end())
            for (const auto row : found->second)
                if (semanticBindings_[row].operation == operation) result.push_back(semanticBindings_[row]);
        return result;
    }

    std::vector<SemanticBinding> Graph::semanticBindingsForValue(ValueId value) const
    {
        indexSemanticBindings();
        std::vector<SemanticBinding> result;
        if (const auto found = semanticBindingValues_.find(value.index); found != semanticBindingValues_.end())
            for (const auto row : found->second)
                if (semanticBindings_[row].value == value) result.push_back(semanticBindings_[row]);
        return result;
    }

    std::vector<SemanticBinding> Graph::semanticBindingsForNode(SemanticId node) const
    {
        indexSemanticBindings();
        std::vector<SemanticBinding> result;
        if (const auto found = semanticBindingNodes_.find(node); found != semanticBindingNodes_.end())
            for (const auto row : found->second) result.push_back(semanticBindings_[row]);
        return result;
    }

    void Graph::replaceSemanticBindingsForValue(ValueId value, std::span<const SemanticBinding> bindings)
    {
        if (!store_->valueAlive(value))
            throw std::invalid_argument("semantic binding replacement value is not live");
        std::vector<SemanticBinding> replacements(bindings.begin(), bindings.end());
        for (const auto& binding : replacements) {
            if (binding.value != value)
                throw std::invalid_argument("semantic binding replacement has a different value");
            validateSemanticBindingEndpoint(binding);
        }
        mutableStore(false);
        indexSemanticBindings();
        while (true) {
            const auto found = semanticBindingValues_.find(value.index);
            if (found == semanticBindingValues_.end()) break;
            eraseSemanticBinding(found->second.back());
        }
        for (auto& binding : replacements) addSemanticBinding(std::move(binding));
    }

    void Graph::replaceSemanticBindingsForNode(SemanticId node, std::span<const SemanticBinding> bindings)
    {
        if (!semanticTree_ || !semanticTree_->contains(node))
            throw std::invalid_argument("semantic binding replacement Node is not live");
        std::vector<SemanticBinding> replacements(bindings.begin(), bindings.end());
        for (const auto& binding : replacements) {
            if (binding.semantic != node)
                throw std::invalid_argument("semantic binding replacement has a different Node");
            validateSemanticBindingEndpoint(binding);
        }
        mutableStore(false);
        indexSemanticBindings();
        while (true) {
            const auto found = semanticBindingNodes_.find(node);
            if (found == semanticBindingNodes_.end()) break;
            eraseSemanticBinding(found->second.back());
        }
        for (auto& binding : replacements) addSemanticBinding(std::move(binding));
    }

    void Graph::recordSemanticNodeBitSlice(SemanticId before, SemanticId after, int32_t low, int32_t width)
    {
        if (!semanticTree_ || !before || before >= semanticTree_->nextNodeId() ||
            !semanticTree_->contains(after) || before == after || low < 0 || width <= 0 ||
            low > std::numeric_limits<int32_t>::max() - width)
            throw std::invalid_argument("invalid semantic bit-slice lineage");
        semanticNodeBitSlices_.push_back({before, after, low, width});
        if (semanticExchangeObserver_) {
            const std::array<int64_t, 2> coordinates{low, width};
            semanticExchangeObserver_->lineage(before, after, coordinates);
        }
    }

    void Graph::redirectSemanticBindings(ValueId from, ValueId to)
    {
        redirectSemanticBoundaryValues(from, to);
        if (from == to || semanticBindings_.empty()) return;
        indexSemanticBindings();
        auto found = semanticBindingValues_.find(from.index);
        if (found == semanticBindingValues_.end()) return;
        auto indices = std::move(found->second);
        semanticBindingValues_.erase(found);
        auto& target = semanticBindingValues_[to.index];
        for (const auto index : indices) semanticBindings_[index].value = to;
        target.insert(target.end(), indices.begin(), indices.end());
    }

    void Graph::remapSemanticBindingValues(std::span<const ValueId> sourceValues,
                                           std::span<const ValueId> targetValues)
    {
        if (sourceValues.size() != targetValues.size())
            throw std::invalid_argument("semantic binding value relocation lengths differ");
        std::unordered_set<uint32_t> seen;
        for (std::size_t i = 0; i < sourceValues.size(); ++i) {
            if (!sameValueType(sourceValues[i], targetValues[i]))
                throw std::invalid_argument("semantic binding relocation changes the value type");
            if (!seen.insert(sourceValues[i].index).second)
                throw std::invalid_argument("duplicate semantic binding relocation source");
        }
        indexSemanticBoundaryUses(BoundaryValueIndex);
        std::vector<std::pair<std::size_t, ValueId>> referenceUpdates;
        for (std::size_t i = 0; i < sourceValues.size(); ++i)
            if (const auto found = semanticBoundaryValues_.find(sourceValues[i].index); found != semanticBoundaryValues_.end())
                for (const auto row : found->second) {
                    const auto& use = semanticBoundaryUses_[row];
                    if (use.source && use.target && use.value == sourceValues[i]) referenceUpdates.emplace_back(row, targetValues[i]);
                }
        for (const auto& [row, target] : referenceUpdates) {
            auto& use = semanticBoundaryUses_[row];
            if (semanticExchangeObserver_) semanticExchangeObserver_->touch(use.target, false);
            if (use.value) eraseIndexedRow(semanticBoundaryValues_, semanticBoundaryValueSlots_, use.value.index, row);
            use.value = target;
            if (use.value) appendIndexedRow(semanticBoundaryValues_, semanticBoundaryValueSlots_, use.value.index, row);
            if (use.operandIndex == std::numeric_limits<uint32_t>::max() && use.user) {
                if (semanticBoundaryIndexMask_ & BoundaryOperationIndex)
                    eraseIndexedRow(semanticBoundaryOperations_, semanticBoundaryOperationSlots_, use.user.index, row);
                use.user = {};
            }
        }
        if (semanticBindings_.empty()) return;
        indexSemanticBindings();
        std::vector<std::pair<std::size_t, ValueId>> updates;
        for (std::size_t i = 0; i < sourceValues.size(); ++i) {
            if (const auto found = semanticBindingValues_.find(sourceValues[i].index);
                found != semanticBindingValues_.end())
                for (const auto row : found->second) updates.emplace_back(row, targetValues[i]);
        }
        if (updates.empty()) return;
        mutableStore(false);
        for (const auto source : sourceValues) semanticBindingValues_.erase(source.index);
        for (const auto& [row, target] : updates) {
            semanticBindings_[row].value = target;
            semanticBindingValues_[target.index].push_back(row);
        }
    }

    void Graph::eraseSemanticBinding(std::size_t index)
    {
        const auto unlink = [&](auto& map, uint32_t key, std::size_t row) {
            if (!key) return;
            const auto found = map.find(key);
            auto& rows = found->second;
            rows.erase(std::find(rows.begin(), rows.end(), row));
            if (rows.empty()) map.erase(found);
        };
        const auto removed = semanticBindings_[index];
        unlink(semanticBindingValues_, removed.value.index, index);
        unlink(semanticBindingOps_, removed.operation.index, index);
        unlink(semanticBindingNodes_, removed.semantic, index);
        const auto last = semanticBindings_.size() - 1;
        if (index != last) {
            semanticBindings_[index] = std::move(semanticBindings_[last]);
            const auto& moved = semanticBindings_[index];
            if (moved.value) {
                auto& rows = semanticBindingValues_.at(moved.value.index);
                *std::find(rows.begin(), rows.end(), last) = index;
            }
            if (moved.operation) {
                auto& rows = semanticBindingOps_.at(moved.operation.index);
                *std::find(rows.begin(), rows.end(), last) = index;
            }
            auto& rows = semanticBindingNodes_.at(moved.semantic);
            *std::find(rows.begin(), rows.end(), last) = index;
        }
        semanticBindings_.pop_back();
    }

    void Graph::eraseSemanticBindings(ValueId value)
    {
        eraseSemanticBoundaryUses(value);
        if (semanticBindings_.empty()) return;
        indexSemanticBindings();
        while (true) {
            const auto found = semanticBindingValues_.find(value.index);
            if (found == semanticBindingValues_.end()) break;
            eraseSemanticBinding(found->second.back());
        }
    }

    void Graph::eraseSemanticBindings(OperationId operation)
    {
        eraseSemanticBoundaryUses(operation);
        if (semanticBindings_.empty()) return;
        indexSemanticBindings();
        while (true) {
            const auto found = semanticBindingOps_.find(operation.index);
            if (found == semanticBindingOps_.end()) break;
            eraseSemanticBinding(found->second.back());
        }
    }

    void Graph::remapSemanticBindingsFrom(const Graph& source,
        std::span<const ValueId> sourceValues, std::span<const ValueId> targetValues,
        std::span<const OperationId> sourceOps, std::span<const OperationId> targetOps,
        std::span<const SemanticId> nodeMap)
    {
        if (source.semanticBindings_.empty() && source.semanticBoundaryUses_.empty()) return;
        if (this == &source || sourceValues.size() != targetValues.size() || sourceOps.size() != targetOps.size() ||
            nodeMap.empty() || !semanticTree_ || !source.semanticTree_)
            throw std::invalid_argument("invalid semantic binding relocation");
        std::unordered_map<uint32_t, ValueId> values;
        std::unordered_map<uint32_t, OperationId> operations;
        for (const auto& binding : source.semanticBindings_) {
            if (binding.value) values.emplace(binding.value.index, ValueId{});
            if (binding.operation) operations.emplace(binding.operation.index, OperationId{});
        }
        for (const auto& use : source.semanticBoundaryUses_) if (use.source && use.target) {
            if (use.value) values.emplace(use.value.index, ValueId{});
            if (use.user) operations.emplace(use.user.index, OperationId{});
        }
        for (std::size_t i = 0; i < sourceValues.size(); ++i) {
            sourceValues[i].assertGraph(source.id());
            targetValues[i].assertGraph(id());
            if (auto found = values.find(sourceValues[i].index); found != values.end()) {
                if (found->second && found->second != targetValues[i])
                    throw std::invalid_argument("conflicting semantic binding value relocation");
                found->second = targetValues[i];
            }
        }
        for (std::size_t i = 0; i < sourceOps.size(); ++i) {
            sourceOps[i].assertGraph(source.id());
            targetOps[i].assertGraph(id());
            if (auto found = operations.find(sourceOps[i].index); found != operations.end()) {
                if (found->second && found->second != targetOps[i])
                    throw std::invalid_argument("conflicting semantic binding operation relocation");
                found->second = targetOps[i];
            }
        }
        for (auto binding : source.semanticBindings_) {
            if (binding.semantic >= nodeMap.size() || !semanticTree_->contains(nodeMap[binding.semantic]))
                throw std::invalid_argument("missing semantic binding Node relocation");
            binding.semantic = nodeMap[binding.semantic];
            if (binding.value) {
                binding.value = values.at(binding.value.index);
                if (!binding.value) throw std::invalid_argument("missing semantic binding value relocation");
            }
            if (binding.operation) {
                binding.operation = operations.at(binding.operation.index);
                if (!binding.operation) throw std::invalid_argument("missing semantic binding operation relocation");
            }
            addSemanticBinding(std::move(binding));
        }
        for (auto use : source.semanticBoundaryUses_) {
            if (!use.source || !use.target) continue;
            if (use.source >= nodeMap.size() || use.target >= nodeMap.size() ||
                !semanticTree_->contains(nodeMap[use.source]) || !semanticTree_->contains(nodeMap[use.target]))
                throw std::invalid_argument("missing semantic boundary Node relocation");
            use.source = nodeMap[use.source]; use.target = nodeMap[use.target];
            if (use.value) {
                use.value = values.at(use.value.index);
                if (!use.value) throw std::invalid_argument("missing semantic boundary value relocation");
            }
            if (use.user) {
                use.user = operations.at(use.user.index);
                if (!use.user) throw std::invalid_argument("missing semantic boundary user relocation");
            }
            addSemanticBoundaryUse(std::move(use));
        }
    }

    SemanticTreeAppendResult Graph::appendSemanticTree(const Graph& source, SemanticPathId parent,
                                                       std::string_view rootName)
    {
        if (!source.semanticTree_ || this == &source) return {};
        if (!semanticTree_) throw std::invalid_argument("target Graph has no SemanticTree");
        mutableStore();
        return semanticTree_->appendTree(*source.semanticTree_, parent, rootName);
    }

    SemanticTreePruneStats Graph::pruneSemanticTree()
    {
        if (!semanticTree_) return {};
        mutableStore(false);
        // Empty-op Nodes are source boundaries too. Only unused Paths may vanish.
        return semanticTree_->pruneEmptyPaths();
    }

    std::vector<OperationId> Graph::semanticNodeOperations(SemanticId id) const
    {
        if (!semanticTree_) throw std::invalid_argument("Graph has no SemanticTree");
        std::vector<OperationId> result;
        result.reserve(semanticTree_->operations(id).size());
        for (const auto ref : semanticTree_->operations(id))
            result.push_back(OperationId{ref.index, ref.generation, graphId_});
        return result;
    }

    std::vector<ValueId> Graph::semanticNodeAnchors(SemanticId id) const
    {
        if (!semanticTree_) throw std::invalid_argument("Graph has no SemanticTree");
        std::vector<ValueId> result;
        result.reserve(semanticTree_->anchors(id).size());
        for (const auto ref : semanticTree_->anchors(id))
            result.push_back(ValueId{ref.index, ref.generation, graphId_});
        return result;
    }

    SemanticNodeState Graph::semanticNodeState(SemanticId id) const
    {
        if (!semanticTree_) throw std::invalid_argument("Graph has no SemanticTree");
        SemanticNodeState result{id, semanticTree_->node(id).parent,
                                 std::string(semanticTree_->name(id)),
                                 semanticNodeOperations(id), semanticNodeAnchors(id)};
        const auto order = [](const auto& lhs, const auto& rhs) {
            return std::tie(lhs.index, lhs.generation) < std::tie(rhs.index, rhs.generation);
        };
        std::sort(result.operations.begin(), result.operations.end(), order);
        std::sort(result.anchors.begin(), result.anchors.end(), order);
        return result;
    }

    void Graph::setSemanticNodeMutationObserver(SemanticNodeMutationObserver* observer)
    {
        if (observer && semanticNodeObserver_ && observer != semanticNodeObserver_)
            throw std::logic_error("Graph already has a Semantic Node mutation observer");
        semanticNodeObserver_ = observer;
    }

    void Graph::setSemanticExchangeObserver(SemanticExchangeObserver* observer)
    {
        if (observer && semanticExchangeObserver_ && observer != semanticExchangeObserver_)
            throw std::logic_error("Graph already has a semantic exchange observer");
        semanticExchangeObserver_ = observer;
    }

    std::vector<SemanticId> Graph::replaceSemanticNodes(std::span<const SemanticId> before,
                                                       std::span<const SemanticNodeState> after)
    {
        if (!semanticTree_) throw std::invalid_argument("Graph has no SemanticTree");
        if (after.empty() && !before.empty() && before.size() == semanticTree_->size() &&
            !semanticNodeObserver_ && !semanticExchangeObserver_ &&
            std::ranges::equal(before, semanticTree_->nodeIds())) {
            const bool hasMembers = std::ranges::any_of(before, [&](SemanticId id) {
                const auto& node = semanticTree_->node(id);
                return node.operationCount || node.anchorCount;
            });
            auto& builder = mutableStore(hasMembers);
            if (hasMembers) {
                std::ranges::fill(builder.operations_.semantics_, Range{});
                std::ranges::fill(builder.values_.semantics_, Range{});
            }
            // No observers or surviving endpoints. Keep row numbers and
            // inactive rows intact, and discard all reverse indexes at once.
            for (auto& use : semanticBoundaryUses_)
                if (use.source && use.target) use.source = use.target = 0;
            clearSemanticBoundaryIndexes();
            semanticBindings_.clear();
            semanticBindingValues_.clear();
            semanticBindingOps_.clear();
            semanticBindingNodes_.clear();
            semanticTree_->retireAllNodes();
            return {};
        }
        std::unordered_set<SemanticId> removed, retained;
        for (const auto id : before) {
            if (!semanticTree_->contains(id) || !removed.insert(id).second)
                throw std::invalid_argument("invalid or duplicate replacement Semantic Node");
        }
        std::set<std::pair<SemanticPathId, std::string>> names;
        for (const auto& state : after) {
            if (state.id && (!removed.contains(state.id) || !retained.insert(state.id).second))
                throw std::invalid_argument("replacement cannot overwrite an unrelated Semantic Node");
            if (!semanticTree_->pathContains(state.parent) || state.name.empty() ||
                (semanticTree_->namesFlattened() &&
                 (state.parent != semanticTree_->root() || !SemanticTree::validQualifiedName(state.name))))
                throw std::invalid_argument("replacement Semantic Node name or parent is invalid");
            if (!names.emplace(state.parent, state.name).second)
                throw std::invalid_argument("duplicate names in Semantic Node replacement");
            if (const auto collision = semanticTree_->findNode(state.parent, state.name);
                collision && !removed.contains(collision))
                throw std::invalid_argument("replacement Semantic Node name already exists");
            const bool flatRoot = semanticTree_->namesFlattened() && state.parent == semanticTree_->root();
            if (!flatRoot && semanticTree_->findPath(state.parent, state.name))
                throw std::invalid_argument("replacement Semantic Node name collides with a Path");
            for (const auto operation : state.operations) {
                operation.assertGraph(graphId_);
                if (operation.generation || !store_->opAlive(operation))
                    throw std::invalid_argument("replacement Semantic Node operation is not live");
            }
            for (const auto value : state.anchors) {
                value.assertGraph(graphId_);
                if (value.generation || !store_->valueAlive(value))
                    throw std::invalid_argument("replacement Semantic Node anchor is not live");
            }
        }
        if (semanticNodeObserver_) {
            // Zero validates an add-only transaction before allocating its IDs.
            semanticNodeObserver_->beforeNodeChange(0);
            for (const auto id : before) semanticNodeObserver_->beforeNodeChange(id);
        }
        auto* exchangeObserver = semanticExchangeObserver_ &&
            !semanticExchangeObserver_->diagnosticOperationRemovalOnly() ? semanticExchangeObserver_ : nullptr;
        if (exchangeObserver) {
            exchangeObserver->touch(0, false);
            for (const auto id : before) exchangeObserver->touch(id, false);
        }
        mutableStore(false);
        std::vector<SemanticId> result;
        result.reserve(after.size());
        for (const auto& state : after) {
            const auto id = state.id ? state.id : semanticTree_->addNode(state.parent, state.name);
            if (!state.id && semanticNodeObserver_) semanticNodeObserver_->afterNodeAdded(id);
            if (!state.id && exchangeObserver) exchangeObserver->added(id);
            result.push_back(id);
        }
        // Collect each physical entity once. Shared implementation may have many
        // owners; removing them one Node at a time would be quadratic.
        std::unordered_map<OperationId, std::vector<SemanticId>, OperationIdHash> operations;
        std::unordered_map<ValueId, std::vector<SemanticId>, ValueIdHash> anchors;
        const auto current = [&](auto& updates, auto entity, auto owners) -> std::vector<SemanticId>& {
            auto [entry, inserted] = updates.try_emplace(entity);
            if (inserted) for (const auto owner : owners)
                if (!removed.contains(owner)) entry->second.push_back(owner);
            return entry->second;
        };
        for (const auto id : before) {
            for (const auto operation : semanticNodeOperations(id))
                current(operations, operation, opSemanticIds(operation));
            for (const auto value : semanticNodeAnchors(id)) {
                if (exchangeObserver && !retained.contains(id))
                    exchangeObserver->nodeAnchorRetiring(id, value);
                current(anchors, value, valueSemanticIds(value));
            }
        }
        for (std::size_t index = 0; index < after.size(); ++index) {
            for (const auto operation : after[index].operations)
                current(operations, operation, opSemanticIds(operation)).push_back(result[index]);
            for (const auto value : after[index].anchors)
                current(anchors, value, valueSemanticIds(value)).push_back(result[index]);
        }
        for (const auto& [operation, owners] : operations) setOpSemanticIds(operation, owners);
        for (const auto& [value, owners] : anchors) setValueSemanticIds(value, owners);
        for (std::size_t index = 0; index < after.size(); ++index)
            if (after[index].id)
                semanticTree_->renameNode(result[index], after[index].parent, after[index].name);
        for (const auto id : before) if (!retained.contains(id)) {
            if (exchangeObserver) {
                indexSemanticBoundaryUses(BoundarySourceIndex);
                if (id < semanticBoundarySources_.size())
                    for (const auto index : semanticBoundarySources_[id]) {
                        const auto& use = semanticBoundaryUses_[index];
                        if (use.source == id && use.target)
                            exchangeObserver->nodeBoundaryRetiring(use);
                    }
            }
            eraseSemanticBoundaryUses(id);
            semanticTree_->eraseNode(id);
        }
        if (removed.size() != retained.size() && !semanticBindings_.empty()) {
            indexSemanticBindings();
            for (const auto id : before) if (!retained.contains(id)) {
                while (true) {
                    const auto found = semanticBindingNodes_.find(id);
                    if (found == semanticBindingNodes_.end()) break;
                    eraseSemanticBinding(found->second.back());
                }
            }
        }
        return result;
    }

    SemanticId Graph::addSemanticNode(const SemanticNodeState& state)
    {
        if (state.id) throw std::invalid_argument("new Semantic Node must request a fresh ID");
        if (state.operations.empty() && state.anchors.empty()) {
            if (!semanticTree_) throw std::invalid_argument("Graph has no SemanticTree");
            if (!semanticTree_->pathContains(state.parent) || state.name.empty() ||
                (semanticTree_->namesFlattened() &&
                 (state.parent != semanticTree_->root() || !SemanticTree::validQualifiedName(state.name))))
                throw std::invalid_argument("replacement Semantic Node name or parent is invalid");
            if (semanticTree_->findNode(state.parent, state.name))
                throw std::invalid_argument("replacement Semantic Node name already exists");
            const bool flatRoot = semanticTree_->namesFlattened() && state.parent == semanticTree_->root();
            if (!flatRoot && semanticTree_->findPath(state.parent, state.name))
                throw std::invalid_argument("replacement Semantic Node name collides with a Path");
            // Empty leaves need no membership replacement or temporary name set.
            // Refuse an inactive observer transaction before allocating an ID.
            if (semanticNodeObserver_) semanticNodeObserver_->beforeNodeChange(0);
            if (semanticExchangeObserver_) semanticExchangeObserver_->touch(0, false);
            mutableStore(false);
            const auto id = semanticTree_->addNode(state.parent, state.name);
            if (semanticNodeObserver_) semanticNodeObserver_->afterNodeAdded(id);
            if (semanticExchangeObserver_) semanticExchangeObserver_->added(id);
            return id;
        }
        return replaceSemanticNodes({}, std::span<const SemanticNodeState>(&state, 1)).front();
    }

    void Graph::eraseSemanticNode(SemanticId id)
    {
        replaceSemanticNodes(std::span<const SemanticId>(&id, 1), {});
    }

    void Graph::renameSemanticNode(SemanticId id, std::string_view name)
    {
        if (!semanticTree_) throw std::invalid_argument("Graph has no SemanticTree");
        const auto parent = semanticTree_->node(id).parent;
        if (const auto collision = semanticTree_->findNode(parent, name); collision && collision != id)
            throw std::invalid_argument("Semantic Node rename collides with another Node");
        const bool flatRoot = semanticTree_->namesFlattened() && parent == semanticTree_->root();
        if (!flatRoot && semanticTree_->findPath(parent, name))
            throw std::invalid_argument("Semantic Node rename collides with a Path");
        if (name.empty() || (semanticTree_->namesFlattened() && !SemanticTree::validQualifiedName(name)))
            throw std::invalid_argument("invalid Semantic Node rename");
        if (semanticNodeObserver_) semanticNodeObserver_->beforeNodeChange(id);
        if (semanticExchangeObserver_) semanticExchangeObserver_->touch(id, false);
        mutableStore(false);
        semanticTree_->renameNode(id, parent, name);
    }

    std::string Graph::validateUseLists(std::size_t threads) const
    {
        const auto& operations = store_->operations_;
        const auto& values = store_->values_;
        const auto& valueUsers = store_->valueUsers_;
        const auto fail = [](std::size_t op, std::size_t value, std::size_t index,
                             std::string_view reason) {
            return "use-list mismatch: op=" + std::to_string(op) + " value=" + std::to_string(value) +
                " index=" + std::to_string(index) + ": " + std::string(reason);
        };
        const auto validStorage = [](const auto& range) {
            const auto* pool = range.backingPool();
            if (!pool) return range.empty();
            return range.offset() <= pool->size() && range.size() <= pool->size() - range.offset();
        };
        if (operations.operands_.size() != operations.size() ||
            operations.operandUseIndices_.size() != operations.size() ||
            operations.alive_.size() != operations.size())
            return fail(0, 0, 0, "operation columns have different lengths");
        if (valueUsers.size() != values.size() || values.alive_.size() != values.size())
            return fail(0, 0, 0, "value columns have different lengths");
        const auto checkOperations = [&](std::size_t begin, std::size_t end) -> std::string {
            for (std::size_t row = begin; row < end; ++row) {
                const auto& operands = operations.operands_[row];
                const auto& indices = operations.operandUseIndices_[row];
                if (!operations.alive_[row]) {
                    if (!indices.empty()) return fail(row + 1, 0, 0, "dead operation retains operand use indices");
                    continue;
                }
                if (!validStorage(operands) || !validStorage(indices))
                    return fail(row + 1, 0, 0, "operand or use-index storage is out of range");
                if (operands.size() != indices.size())
                    return fail(row + 1, 0, 0, "operand and use-index counts differ");
                const OperationId operation{static_cast<uint32_t>(row + 1), 0, graphId_};
                for (std::size_t index = 0; index < operands.size(); ++index) {
                    const auto value = operands[index];
                    if (value.graph != graphId_ || value.generation || !value.index || value.index > values.size())
                        return fail(row + 1, value.index, index, "operand has an invalid ValueId");
                    if (!values.alive_[value.index - 1])
                        return fail(row + 1, value.index, index, "operand refers to a dead value");
                    const auto& users = valueUsers[value.index - 1];
                    if (!validStorage(users)) return fail(row + 1, value.index, index, "user storage is out of range");
                    const auto slot = indices[index];
                    if (slot >= users.size()) return fail(row + 1, value.index, index, "operand use slot is out of range");
                    if (users[slot].operation != operation || users[slot].operandIndex != index)
                        return fail(row + 1, value.index, index, "operand use slot points to a different use");
                }
            }
            return {};
        };
        const auto checkValues = [&](std::size_t begin, std::size_t end) -> std::string {
            for (std::size_t row = begin; row < end; ++row) {
                const auto& users = valueUsers[row];
                if (!validStorage(users)) return fail(0, row + 1, 0, "user storage is out of range");
                if (!values.alive_[row] && !users.empty())
                    return fail(users[0].operation.index, row + 1, users[0].operandIndex, "dead value retains uses");
                const ValueId value{static_cast<uint32_t>(row + 1), 0, graphId_};
                for (std::size_t slot = 0; slot < users.size(); ++slot) {
                    const auto& user = users[slot];
                    const auto operation = user.operation;
                    const auto index = user.operandIndex;
                    if (operation.graph != graphId_ || operation.generation || !operation.index ||
                        operation.index > operations.size())
                        return fail(operation.index, row + 1, index, "use has an invalid OperationId");
                    const auto opRow = operation.index - 1;
                    if (!operations.alive_[opRow]) return fail(operation.index, row + 1, index, "use refers to a dead operation");
                    const auto& operands = operations.operands_[opRow];
                    if (index >= operands.size() || operands[index] != value)
                        return fail(operation.index, row + 1, index, "use does not refer back to this value");
                    if (operations.operandUseIndices_[opRow][index] != slot)
                        return fail(operation.index, row + 1, index, "use does not refer back to its slot");
                }
            }
            return {};
        };
        // Reverse checks dereference operand slots validated by the first sweep.
        // Wait for all ranges and report the first mismatch in serial row order.
        constexpr std::size_t chunk = 32768;
        threads = std::min(threads, std::max(operations.size(), values.size()) / chunk);
        if (threads < 2) {
            if (auto issue = checkOperations(0, operations.size()); !issue.empty()) return issue;
            return checkValues(0, values.size());
        }
        detail::BlockExecutor pool(threads);
        const auto check = [&](std::size_t count, const auto& inspect) -> std::string {
            std::vector<std::string> issues((count + chunk - 1) / chunk);
            try {
                for (std::size_t i = 0; i < issues.size(); ++i)
                    pool.submit([&, i] { issues[i] = inspect(i * chunk, std::min(count, (i + 1) * chunk)); });
            } catch (...) {
                pool.wait(); // Keep captured issue slots alive until queued tasks drain.
                throw;
            }
            pool.wait();
            for (const auto& issue : issues)
                if (!issue.empty()) return issue;
            return {};
        };
        if (auto issue = check(operations.size(), checkOperations); !issue.empty()) return issue;
        return check(values.size(), checkValues);
    }

    std::vector<std::string> Graph::validateSemanticTree() const
    {
        std::vector<std::string> errors;
        if (!semanticTree_) {
            for (const auto op : operations())
                if (!opSemanticIds(op).empty()) errors.push_back("operation has Node IDs without a SemanticTree");
            for (const auto value : values())
                if (!valueSemanticIds(value).empty()) errors.push_back("value has Node IDs without a SemanticTree");
            return errors;
        }
        const auto& tree = *semanticTree_;
        struct NameKey {
            SemanticPathId parent;
            std::string_view name;
            bool operator==(const NameKey&) const = default;
        };
        struct NameHash {
            std::size_t operator()(const NameKey& key) const noexcept {
                return std::hash<std::string_view>{}(key.name) ^ (std::size_t(key.parent) * 0x9e3779b9u);
            }
        };
        slang::flat_hash_set<NameKey, NameHash> names;
        names.reserve(tree.size() + tree.pathCount());
        if (!tree.pathContains(tree.root()) || tree.pathEntry(tree.root()).parent)
            errors.push_back("SemanticTree root Path is invalid");
        std::vector<uint8_t> pathState(tree.pathCapacity(), 0);
        const auto paths = tree.pathIds();
        for (const auto start : paths) {
            auto current = start;
            while (current && tree.pathContains(current) && !pathState[current]) {
                pathState[current] = 1;
                current = tree.pathEntry(current).parent;
            }
            if (current && tree.pathContains(current) && pathState[current] == 1)
                errors.push_back("SemanticTree contains a Path cycle");
            current = start;
            while (current && tree.pathContains(current) && pathState[current] == 1) {
                pathState[current] = 2;
                current = tree.pathEntry(current).parent;
            }
        }
        for (const auto id : paths) {
            if (id == tree.root()) continue;
            const auto parent = tree.pathEntry(id).parent;
            if (!tree.pathContains(parent)) errors.push_back("Path has an invalid parent Path");
            if (!names.insert({parent, tree.pathName(id)}).second)
                errors.push_back("duplicate SemanticTree child name: " + std::string(tree.pathName(id)));
        }
        std::size_t forwardOps = 0, forwardAnchors = 0, reverseOps = 0, reverseAnchors = 0;
        std::unordered_map<uint32_t, std::unordered_set<SemanticId>> opLookup, valueLookup;
        for (const auto op : operations()) {
            const auto ids = opSemanticIds(op);
            reverseOps += ids.size();
            std::unordered_set<SemanticId> seen;
            for (std::size_t index = 0; index < ids.size(); ++index) {
                const auto id = ids[index];
                if (!tree.contains(id)) errors.push_back("operation refers to an invalid Node");
                if (ids.size() >= 64 ? !seen.insert(id).second :
                    std::find(ids.begin(), ids.begin() + index, id) != ids.begin() + index)
                    errors.push_back("duplicate operation Node ID");
            }
            if (ids.size() >= 64) opLookup.emplace(op.index, std::move(seen));
        }
        for (const auto value : values()) {
            const auto ids = valueSemanticIds(value);
            reverseAnchors += ids.size();
            std::unordered_set<SemanticId> seen;
            for (std::size_t index = 0; index < ids.size(); ++index) {
                const auto id = ids[index];
                if (!tree.contains(id)) errors.push_back("value refers to an invalid Node");
                if (ids.size() >= 64 ? !seen.insert(id).second :
                    std::find(ids.begin(), ids.begin() + index, id) != ids.begin() + index)
                    errors.push_back("duplicate value Node ID");
            }
            if (ids.size() >= 64) valueLookup.emplace(value.index, std::move(seen));
        }
        const auto& semanticIds = store_->topology_->semantics;
        const auto checkedSemanticRange = [&](Range range, const char* message) {
            if (range.offset > semanticIds.size() || range.count > semanticIds.size() - range.offset)
                throw std::out_of_range(message);
            return std::span<const SemanticId>(semanticIds.data() + range.offset, range.count);
        };
        for (const auto id : tree.nodeIds()) {
            const auto parent = tree.node(id).parent;
            const auto name = tree.name(id);
            if (tree.namesFlattened() && !SemanticTree::validQualifiedName(name))
                errors.push_back("invalid flattened Semantic Node name");
            if (!tree.pathContains(parent)) errors.push_back("Node has an invalid parent Path");
            if (!names.insert({parent, name}).second)
                errors.push_back("duplicate SemanticTree child name: " + std::string(name));
            slang::SmallVector<uint64_t, 8> refs;
            std::unordered_set<uint64_t> largeRefs;
            const auto duplicate = [&](SemanticEntityRef ref, std::size_t count) {
                const auto key = (uint64_t(ref.generation) << 32) | ref.index;
                if (count >= 64) return !largeRefs.insert(key).second;
                if (std::find(refs.begin(), refs.end(), key) != refs.end()) return true;
                refs.push_back(key);
                return false;
            };
            const auto operationRefs = tree.operations(id);
            for (const auto ref : operationRefs) {
                ++forwardOps;
                if (duplicate(ref, operationRefs.size()))
                    errors.push_back("duplicate Node operation");
                if (!ref.index || ref.index > store_->operations_.size() || ref.generation ||
                    !store_->operations_.alive_[ref.index - 1]) {
                    errors.push_back("Node operation is not live");
                    continue;
                }
                const auto ids = checkedSemanticRange(store_->operations_.semantics_[ref.index - 1],
                    "operation semantic list is out of range");
                bool missing;
                if (ids.size() < 64) missing = std::find(ids.begin(), ids.end(), id) == ids.end();
                else {
                    const auto cached = opLookup.find(ref.index);
                    missing = cached == opLookup.end() ? std::find(ids.begin(), ids.end(), id) == ids.end() :
                        !cached->second.contains(id);
                }
                if (missing) errors.push_back("Node operation reverse membership differs");
            }
            refs.clear();
            largeRefs.clear();
            const auto anchorRefs = tree.anchors(id);
            for (const auto ref : anchorRefs) {
                ++forwardAnchors;
                if (duplicate(ref, anchorRefs.size()))
                    errors.push_back("duplicate Node anchor");
                if (!ref.index || ref.index > store_->values_.size() || ref.generation ||
                    !store_->values_.alive_[ref.index - 1]) {
                    errors.push_back("Node anchor is not live");
                    continue;
                }
                const auto ids = checkedSemanticRange(store_->values_.semantics_[ref.index - 1],
                    "value semantic list is out of range");
                bool missing;
                if (ids.size() < 64) missing = std::find(ids.begin(), ids.end(), id) == ids.end();
                else {
                    const auto cached = valueLookup.find(ref.index);
                    missing = cached == valueLookup.end() ? std::find(ids.begin(), ids.end(), id) == ids.end() :
                        !cached->second.contains(id);
                }
                if (missing) errors.push_back("Node anchor reverse membership differs");
            }
        }
        if (forwardOps != reverseOps) errors.push_back("Node operation membership counts differ");
        if (forwardAnchors != reverseAnchors) errors.push_back("Node anchor membership counts differ");
        if (tree.namesFlattened() && !tree.isFlat()) errors.push_back("flattened tree contains internal Paths");
        for (const auto& use : semanticBoundaryUses_) {
            if (!use.source && !use.target) continue;
            if (!tree.contains(use.source) || !tree.contains(use.target))
                errors.push_back("semantic boundary refers to an invalid Node");
            if (use.kind.empty()) errors.push_back("semantic boundary has an empty kind");
            if (use.value && (use.value.graph != id() || !store_->valueAlive(use.value)))
                errors.push_back("semantic boundary value is not live");
            if (use.user && (use.user.graph != id() || !store_->opAlive(use.user)))
                errors.push_back("semantic boundary user is not live");
            else if (use.user && use.operandIndex != std::numeric_limits<uint32_t>::max()) {
                const auto operands = opOperands(use.user);
                if (use.operandIndex >= operands.size() || operands[use.operandIndex] != use.value)
                    errors.push_back("semantic boundary operand evidence differs");
            }
        }
        return errors;
    }

    std::span<const SemanticId> Graph::valueSemanticIds(ValueId value) const
    {
        const std::size_t row = store_->valueIndex(value);
        const Range range = store_->values_.semantics_[row];
        const auto& ids = store_->topology_->semantics;
        if (range.offset > ids.size() || range.count > ids.size() - range.offset)
            throw std::out_of_range("value semantic list is out of range");
        return std::span<const SemanticId>(ids.data() + range.offset, range.count);
    }

    namespace {
        struct SemanticMembershipUpdate {
            slang::SmallVector<SemanticId, 4> unique, removed, added;
        };
        SemanticMembershipUpdate prepareSemanticMembers(const SemanticTree* tree,
            std::span<const SemanticId> oldIds, std::span<const SemanticId> newIds)
        {
            SemanticMembershipUpdate result;
            auto& unique = result.unique;
            unique.reserve(newIds.size());
            if (newIds.size() < 64) {
                for (const auto id : newIds) {
                    if (!tree || !tree->contains(id)) throw std::invalid_argument("invalid Semantic Node ID");
                    if (std::find(unique.begin(), unique.end(), id) == unique.end()) unique.push_back(id);
                }
            } else {
                slang::flat_hash_set<SemanticId, std::hash<SemanticId>> seen;
                seen.reserve(newIds.size());
                for (const auto id : newIds) {
                    if (!tree || !tree->contains(id)) throw std::invalid_argument("invalid Semantic Node ID");
                    if (seen.insert(id).second) unique.push_back(id);
                }
            }
            if (oldIds.size() + unique.size() < 64) {
                for (const auto id : oldIds)
                    if (std::find(unique.begin(), unique.end(), id) == unique.end()) result.removed.push_back(id);
                for (const auto id : unique)
                    if (std::find(oldIds.begin(), oldIds.end(), id) == oldIds.end()) result.added.push_back(id);
            } else {
                slang::flat_hash_set<SemanticId, std::hash<SemanticId>> oldSet(oldIds.begin(), oldIds.end());
                slang::flat_hash_set<SemanticId, std::hash<SemanticId>> newSet(unique.begin(), unique.end());
                for (const auto id : oldIds) if (!newSet.contains(id)) result.removed.push_back(id);
                for (const auto id : unique) if (!oldSet.contains(id)) result.added.push_back(id);
            }
            return result;
        }
    }

    void Graph::setValueSemanticIds(ValueId value, std::span<const SemanticId> ids)
    {
        GraphStore& builder = mutableStore();
        const std::size_t row = builder.valueIndex(value);
        if (!ids.empty() && !builder.valueAlive(value))
            throw std::invalid_argument("Semantic Node anchor is not live");
        const auto previous = valueSemanticIds(value);
        if (previous.empty() && ids.empty()) {
            builder.values_.semantics_[row] = {};
            return;
        }
        const auto update = prepareSemanticMembers(semanticTree(), previous, ids);
        if (semanticNodeObserver_) {
            for (const auto id : update.removed) semanticNodeObserver_->beforeNodeChange(id);
            for (const auto id : update.added) semanticNodeObserver_->beforeNodeChange(id);
        }
        if (semanticExchangeObserver_) {
            for (const auto id : update.removed) semanticExchangeObserver_->touch(id, false);
            for (const auto id : update.added) semanticExchangeObserver_->touch(id, false);
            if (!update.removed.empty() || !update.added.empty()) {
                // The public walker indexes every fallback reader before
                // consulting value ownership. Exact boundary references do
                // not depend on these owners; physical users' op owners are
                // neither necessary nor the actual transitive readers.
                semanticExchangeObserver_->valueDependenciesChanged(value);
            }
        }
        // Allocate before publishing either direction of the relation.
        const auto range = builder.storeSemanticIds({update.unique.data(), update.unique.size()});
        if (semanticTree_) {
            semanticTree_->reserveMembers(update.added.size());
            for (const auto id : update.removed) semanticTree_->removeAnchor(id, {value.index, value.generation});
            for (const auto id : update.added) semanticTree_->addAnchor(id, {value.index, value.generation});
        }
        builder.values_.semantics_[row] = range;
    }

    namespace {
        void appendUniqueSemanticIds(slang::SmallVector<SemanticId, 4>& merged,
                                     std::span<const SemanticId> ids)
        {
            // Preserve first-seen order without quadratic scans for large lists.
            if (ids.size() < 8 || merged.size() + ids.size() < 64) {
                for (const SemanticId id : ids)
                    if (std::find(merged.begin(), merged.end(), id) == merged.end()) merged.push_back(id);
                return;
            }
            slang::flat_hash_set<SemanticId, std::hash<SemanticId>> seen;
            seen.reserve(merged.size() + ids.size());
            for (const SemanticId id : merged) seen.insert(id);
            for (const SemanticId id : ids)
                if (seen.insert(id).second) merged.push_back(id);
        }
    }

    void Graph::addValueSemanticIds(ValueId value, std::span<const SemanticId> ids)
    {
        if (ids.empty()) return;
        slang::SmallVector<SemanticId, 4> merged;
        const auto existing = valueSemanticIds(value);
        if (ids.data() == existing.data() && ids.size() <= existing.size()) return;
        merged.append(existing.begin(), existing.end());
        appendUniqueSemanticIds(merged, ids);
        if (merged.size() != existing.size()) setValueSemanticIds(value,
            std::span<const SemanticId>(merged.data(), merged.size()));
    }

    void Graph::mergeValueSemanticIds(ValueId target, ValueId source)
    {
        if (target == source) return;
        addValueSemanticIds(target, valueSemanticIds(source));
    }

    std::span<const SemanticId> Graph::opSemanticIds(OperationId op) const
    {
        const std::size_t row = store_->opIndex(op);
        const Range range = store_->operations_.semantics_[row];
        const auto& ids = store_->topology_->semantics;
        if (range.offset > ids.size() || range.count > ids.size() - range.offset)
            throw std::out_of_range("operation semantic list is out of range");
        return std::span<const SemanticId>(ids.data() + range.offset, range.count);
    }

    void Graph::setOpSemanticIds(OperationId op, std::span<const SemanticId> ids)
    {
        GraphStore& builder = mutableStore();
        const std::size_t row = builder.opIndex(op);
        if (!ids.empty() && !builder.opAlive(op))
            throw std::invalid_argument("Semantic Node operation is not live");
        const auto previous = opSemanticIds(op);
        if (previous.empty() && ids.empty()) {
            builder.operations_.semantics_[row] = {};
            return;
        }
        const auto update = prepareSemanticMembers(semanticTree(), previous, ids);
        if (semanticNodeObserver_) {
            for (const auto id : update.removed) semanticNodeObserver_->beforeNodeChange(id);
            for (const auto id : update.added) semanticNodeObserver_->beforeNodeChange(id);
        }
        // Public connections read op membership only for resultless effects.
        // Anchors and physical dependency edits notify the exchange separately.
        if (semanticExchangeObserver_ && builder.operations_.results_[row].empty()) {
            for (const auto id : update.removed) semanticExchangeObserver_->touch(id, false);
            for (const auto id : update.added) semanticExchangeObserver_->touch(id, false);
        }
        const auto range = builder.storeSemanticIds({update.unique.data(), update.unique.size()});
        if (semanticTree_) {
            semanticTree_->reserveMembers(update.added.size());
            for (const auto id : update.removed) semanticTree_->removeOperation(id, {op.index, op.generation});
            for (const auto id : update.added) semanticTree_->addOperation(id, {op.index, op.generation});
        }
        builder.operations_.semantics_[row] = range;
    }

    void Graph::updateOpSemanticIds(OperationId op, std::span<const SemanticId> removed,
                                    std::span<const SemanticId> added, bool preserveOrder)
    {
        const std::size_t row = store_->opIndex(op);
        if (op.generation || !store_->opAlive(op))
            throw std::invalid_argument("Semantic Node operation is not live");
        if (removed.empty() && added.empty()) return;
        constexpr uint8_t Remove = 1, Add = 2, Present = 4;
        const bool useHash = removed.size() + added.size() >= 16;
        slang::SmallVector<std::pair<SemanticId, uint8_t>, 8> small;
        slang::flat_hash_map<SemanticId, uint8_t, std::hash<SemanticId>> hashed;
        if (useHash) hashed.reserve(removed.size() + added.size());
        const auto findFlags = [&](SemanticId id) -> uint8_t* {
            if (useHash) {
                const auto found = hashed.find(id);
                return found == hashed.end() ? nullptr : &found->second;
            }
            for (auto& entry : small) if (entry.first == id) return &entry.second;
            return nullptr;
        };
        const auto flagsFor = [&](SemanticId id) -> uint8_t& {
            if (useHash) return hashed[id];
            if (auto* flags = findFlags(id)) return *flags;
            small.emplace_back(id, 0);
            return small.back().second;
        };
        slang::SmallVector<SemanticId, 4> uniqueRemoved, uniqueAdded, actualRemoved, actualAdded;
        for (const auto id : removed) {
            auto& flags = flagsFor(id);
            if (!(flags & Remove)) uniqueRemoved.push_back(id);
            flags |= Remove;
        }
        for (const auto id : added) {
            if (!semanticTree_ || !semanticTree_->contains(id))
                throw std::invalid_argument("invalid Semantic Node ID");
            auto& flags = flagsFor(id);
            if (!(flags & Add)) uniqueAdded.push_back(id);
            flags |= Add;
        }
        const auto oldIds = opSemanticIds(op);
        const auto observeChanges = [&] {
            if (semanticNodeObserver_) {
                for (const auto id : actualRemoved) semanticNodeObserver_->beforeNodeChange(id);
                for (const auto id : actualAdded) semanticNodeObserver_->beforeNodeChange(id);
            }
            if (semanticExchangeObserver_ && store_->operations_.results_[row].empty()) {
                for (const auto id : actualRemoved) semanticExchangeObserver_->touch(id, false);
                for (const auto id : actualAdded) semanticExchangeObserver_->touch(id, false);
            }
        };
        auto& blocks = store_->topology_->mutableOpSemanticBlocks;
        if (!preserveOrder && (oldIds.size() >= 64 || blocks.contains(row))) {
            auto [entry, inserted] = blocks.try_emplace(row);
            auto& record = entry->second;
            auto& block = record.storage;
            const auto current = store_->operations_.semantics_[row];
            const bool exclusive = !inserted && current.offset == block.offset && current.count <= block.count;
            if (!exclusive || !record.slotsValid || record.slots.size() != current.count) {
                record.slotsValid = false;
                record.slots.clear();
                record.slots.reserve(oldIds.size() + uniqueAdded.size());
                for (std::size_t index = 0; index < oldIds.size(); ++index)
                    record.slots.emplace(oldIds[index], index);
                record.slotsValid = exclusive;
            }
            for (const auto id : uniqueRemoved)
                if (!(*findFlags(id) & Add) && record.slots.contains(id)) actualRemoved.push_back(id);
            for (const auto id : uniqueAdded)
                if (!record.slots.contains(id)) actualAdded.push_back(id);
            if (actualRemoved.empty() && actualAdded.empty()) return;
            observeChanges();
            GraphStore& builder = mutableStore();
            if (semanticTree_) semanticTree_->reserveMembers(actualAdded.size());
            const auto indexedSize = current.count + actualAdded.size();
            if (indexedSize > record.slots.max_load()) {
                record.slots.reserve(indexedSize);
                if (indexedSize > record.slots.max_load())
                    record.slots.rehash(record.slots.bucket_count() + 1);
            }
            const auto required = current.count - actualRemoved.size() + actualAdded.size();
            auto& payload = builder.topology_->semantics;
            if (!exclusive || required > block.count) {
                const auto available = std::numeric_limits<uint32_t>::max() - payload.size();
                if (std::max(required, current.count) > available)
                    throw std::length_error("SemanticId pool capacity");
                const auto requested = std::max<std::size_t>(128, std::max(required, current.count));
                const auto capacity = std::min<std::size_t>(available, requested + requested / 2);
                builder.reserveSemanticIds(capacity);
                const auto offset = payload.size();
                payload.resize(offset + capacity);
                std::copy_n(payload.begin() + current.offset, current.count, payload.begin() + offset);
                block = {offset, capacity};
            }
            auto count = current.count;
            for (const auto id : actualRemoved) {
                const auto found = record.slots.find(id);
                const auto slot = found->second;
                record.slots.erase(found);
                --count;
                if (slot != count) {
                    const auto moved = payload[block.offset + count];
                    payload[block.offset + slot] = moved;
                    record.slots.find(moved)->second = slot;
                }
            }
            for (const auto id : actualAdded) {
                record.slots.emplace(id, count);
                payload[block.offset + count++] = id;
            }
            record.slotsValid = true;
            if (semanticTree_) {
                for (const auto id : actualRemoved) semanticTree_->removeOperation(id, {op.index, op.generation});
                for (const auto id : actualAdded) semanticTree_->addOperation(id, {op.index, op.generation});
            }
            builder.operations_.semantics_[row] = {block.offset, count};
            return;
        }
        slang::SmallVector<SemanticId, 4> updated;
        updated.reserve(oldIds.size() + uniqueAdded.size());
        for (const auto id : oldIds) {
            if (auto* flags = findFlags(id)) {
                *flags |= Present;
                if ((*flags & Remove) && !(*flags & Add)) {
                    actualRemoved.push_back(id);
                    continue;
                }
            }
            updated.push_back(id);
        }
        for (const auto id : uniqueAdded) if (!(*findFlags(id) & Present)) {
            updated.push_back(id);
            actualAdded.push_back(id);
        }
        if (actualRemoved.empty() && actualAdded.empty()) return;
        observeChanges();
        GraphStore& builder = mutableStore();
        if (semanticTree_) semanticTree_->reserveMembers(actualAdded.size());
        if (const auto found = blocks.find(row); found != blocks.end()) {
            found->second.slots.clear();
            found->second.slotsValid = false;
        }
        const auto owners = std::span<const SemanticId>(updated.data(), updated.size());
        const auto range = updated.size() >= 64 ? builder.storeMutableOpSemanticIds(row, owners) :
                                                builder.storeSemanticIds(owners);
        if (semanticTree_) {
            for (const auto id : actualRemoved) semanticTree_->removeOperation(id, {op.index, op.generation});
            for (const auto id : actualAdded) semanticTree_->addOperation(id, {op.index, op.generation});
        }
        builder.operations_.semantics_[row] = range;
    }

    void Graph::addOpSemanticIds(OperationId op, std::span<const SemanticId> ids)
    {
        if (ids.empty()) return;
        slang::SmallVector<SemanticId, 4> merged;
        const auto existing = opSemanticIds(op);
        if (ids.data() == existing.data() && ids.size() <= existing.size()) return;
        merged.append(existing.begin(), existing.end());
        appendUniqueSemanticIds(merged, ids);
        if (merged.size() != existing.size()) setOpSemanticIds(op,
            std::span<const SemanticId>(merged.data(), merged.size()));
    }

    void Graph::mergeOpSemanticIds(OperationId target, OperationId source)
    {
        if (target == source) return;
        addOpSemanticIds(target, opSemanticIds(source));
    }

    std::size_t Graph::remapValueBlockSemantics(const Graph& source,
        std::span<const ValueId> sourceValues, std::span<const ValueId> targetValues,
        std::span<const SemanticId> nodeMap)
    {
        if (sourceValues.size() != targetValues.size())
            throw std::invalid_argument("semantic value block column lengths differ");
        std::size_t annotated = 0;
        std::vector<SemanticId> mapped;
        for (std::size_t i = 0; i < sourceValues.size(); ++i) {
            mapped.clear();
            for (const auto id : source.valueSemanticIds(sourceValues[i])) {
                if (id >= nodeMap.size() || !semanticTree_ || !semanticTree_->contains(nodeMap[id]))
                    throw std::invalid_argument("missing semantic Node relocation");
                mapped.push_back(nodeMap[id]);
            }
            annotated += !mapped.empty();
            setValueSemanticIds(targetValues[i], mapped);
        }
        return annotated;
    }

    std::size_t Graph::remapOperationBlockSemantics(const Graph& source,
        std::span<const OperationId> sourceOps, std::span<const OperationId> targetOps,
        std::span<const SemanticId> nodeMap)
    {
        if (sourceOps.size() != targetOps.size())
            throw std::invalid_argument("semantic operation block column lengths differ");
        std::size_t annotated = 0;
        std::vector<SemanticId> mapped;
        for (std::size_t i = 0; i < sourceOps.size(); ++i) {
            mapped.clear();
            for (const auto id : source.opSemanticIds(sourceOps[i])) {
                if (id >= nodeMap.size() || !semanticTree_ || !semanticTree_->contains(nodeMap[id]))
                    throw std::invalid_argument("missing semantic Node relocation");
                mapped.push_back(nodeMap[id]);
            }
            annotated += !mapped.empty();
            setOpSemanticIds(targetOps[i], mapped);
        }
        return annotated;
    }

    struct Graph::MetadataExtension {
        std::shared_ptr<const std::vector<AttrKV>> common;
        std::once_flag initialized;
        std::vector<AttrKV> contiguous;
    };

    void Design::appendCommonGraphMetadata(std::vector<AttrKV> entries)
    {
        if (entries.empty()) return;
        std::unordered_set<std::string_view> keys;
        for (const auto& entry : entries)
            if (entry.key.empty() || !keys.insert(entry.key).second ||
                !detail::attributeValueIsJsonSerializable(entry.value))
                throw std::invalid_argument("Invalid common graph metadata");
        for (const auto& name : graphOrder_)
            for (const auto segment : findGraph(name)->metadataSegments())
                for (const auto& attr : segment)
                    if (keys.contains(attr.key))
                        throw std::invalid_argument("Duplicate graph metadata: " + attr.key);
        auto common = std::make_shared<const std::vector<AttrKV>>(std::move(entries));
        touch();
        for (const auto& name : graphOrder_) {
            auto& graph = *findGraph(name);
            graph.detachMetadata();
            graph.metadataExtension_ = std::make_shared<Graph::MetadataExtension>();
            graph.metadataExtension_->common = common;
            graph.compacted_ = false;
        }
    }

    std::array<std::span<const AttrKV>, 2> Graph::metadataSegments() const noexcept
    {
        return {metadata_, metadataExtension_ ? std::span<const AttrKV>(*metadataExtension_->common)
                                              : std::span<const AttrKV>{}};
    }

    std::span<const AttrKV> Graph::metadata() const
    {
        if (!metadataExtension_) return metadata_;
        auto& extension = *metadataExtension_;
        if (metadata_.empty()) return *extension.common;
        std::call_once(extension.initialized, [&] {
            auto merged = metadata_;
            merged.insert(merged.end(), extension.common->begin(), extension.common->end());
            extension.contiguous = std::move(merged);
        });
        return extension.contiguous;
    }

    void Graph::detachMetadata()
    {
        if (!metadataExtension_) return;
        const auto& common = *metadataExtension_->common;
        metadata_.insert(metadata_.end(), common.begin(), common.end());
        metadataExtension_.reset();
    }

    const AttributeValue* Graph::findMetadata(std::string_view key) const noexcept
    {
        for (const auto segment : metadataSegments())
            for (const AttrKV& entry : segment)
                if (entry.key == key) return &entry.value;
        return nullptr;
    }

    std::optional<AttributeValue> Graph::metadata(std::string_view key) const
    {
        if (const auto* value = findMetadata(key)) return *value;
        return std::nullopt;
    }

    void Graph::setMetadata(std::string_view key, AttributeValue value)
    {
        if (key.empty() || !detail::attributeValueIsJsonSerializable(value))
            throw std::invalid_argument("Invalid graph metadata");
        std::string ownedKey(key);
        detachMetadata();
        owner_->touch();
        compacted_ = false;
        for (AttrKV& entry : metadata_)
        {
            if (entry.key != ownedKey) continue;
            entry.value = std::move(value);
            return;
        }
        metadata_.push_back({std::move(ownedKey), std::move(value)});
    }

    bool Graph::eraseMetadata(std::string_view key)
    {
        if (!findMetadata(key)) return false;
        const std::string ownedKey(key);
        detachMetadata();
        const auto it = std::find_if(metadata_.begin(), metadata_.end(),
                                     [&](const AttrKV& entry) { return entry.key == ownedKey; });
        owner_->touch();
        compacted_ = false;
        metadata_.erase(it);
        return true;
    }

    SymbolId Graph::internSymbol(std::string_view text)
    {
        const std::size_t count = symbols_.textById_.size();
        const SymbolId symbol = symbols_.intern(text);
        if (symbols_.textById_.size() != count)
        {
            owner_->touch();
            compacted_ = false;
        }
        return store_->symbolBinding(symbol) ? SymbolId::invalid() : symbol;
    }


    SymbolId Graph::lookupSymbol(std::string_view text) const
    {
        return symbols_.lookup(text);
    }

    std::string_view Graph::symbolText(SymbolId id) const
    {
        if (!id.valid())
        {
            return std::string_view{};
        }
        return symbols_.text(id);
    }

    SymbolId Graph::makeInternalOpSym()
    {
        std::string base = Graph::makeInternalBase("op");
        for (;;)
        {
            std::string candidate = base;
            candidate.push_back('_');
            candidate.append(std::to_string(nextInternalOpSym_++));
            if (const SymbolId symbol = symbols_.tryInternFresh(candidate); symbol.valid())
            {
                owner_->touch();
        compacted_ = false;
                return symbol;
            }
        }
    }

    SymbolId Graph::makeInternalValSym()
    {
        std::string base = Graph::makeInternalBase("val");
        for (;;)
        {
            std::string candidate = base;
            candidate.push_back('_');
            candidate.append(std::to_string(nextInternalValSym_++));
            if (const SymbolId symbol = symbols_.tryInternFresh(candidate); symbol.valid())
            {
                owner_->touch();
        compacted_ = false;
                return symbol;
            }
        }
    }

    void Graph::addDeclaredSymbol(SymbolId sym)
    {
        owner_->touch();
        compacted_ = false;
        if (!sym.valid())
        {
            throw std::runtime_error("Declared symbol is invalid");
        }
        if (!symbols_.valid(sym))
        {
            throw std::runtime_error("Declared symbol is not in the graph symbol table");
        }
        const auto [entry, inserted] = declaredSymbolSlots_.try_emplace(sym.value, declaredSymbols_.size());
        if (!inserted) return;
        try {
            declaredSymbols_.push_back(sym);
        } catch (...) {
            declaredSymbolSlots_.erase(entry);
            throw;
        }
    }

    bool Graph::removeDeclaredSymbol(SymbolId sym)
    {
        owner_->touch();
        compacted_ = false;
        if (!sym.valid())
        {
            throw std::runtime_error("Declared symbol is invalid");
        }
        if (!symbols_.valid(sym))
        {
            throw std::runtime_error("Declared symbol is not in the graph symbol table");
        }
        const auto found = declaredSymbolSlots_.find(sym.value);
        if (found == declaredSymbolSlots_.end()) return false;
        const auto slot = found->second;
        const auto moved = declaredSymbols_.back();
        declaredSymbols_[slot] = moved;
        declaredSymbols_.pop_back();
        if (slot < declaredSymbols_.size()) declaredSymbolSlots_.at(moved.value) = slot;
        declaredSymbolSlots_.erase(found);
        return true;
    }

    void Graph::clearDeclaredSymbols()
    {
        owner_->touch();
        compacted_ = false;
        declaredSymbols_.clear();
        declaredSymbolSlots_.clear();
    }

    bool Graph::isDeclaredSymbol(SymbolId sym) const noexcept
    {
        if (!sym.valid())
        {
            return false;
        }
        return declaredSymbolSlots_.contains(sym.value);
    }

    std::span<const SymbolId> Graph::declaredSymbols() const noexcept
    {
        return std::span<const SymbolId>(declaredSymbols_.data(), declaredSymbols_.size());
    }

    std::size_t Graph::addGenerateGroup(SymbolId scope, SymbolId name)
    {
        owner_->touch();
        compacted_ = false;
        if (!scope.valid() || !name.valid())
        {
            throw std::runtime_error("Generate group scope/name symbol is invalid");
        }
        if (!symbols_.valid(scope) || !symbols_.valid(name))
        {
            throw std::runtime_error(
                "Generate group scope/name symbol is not in the graph symbol table");
        }
        generateGroups_.push_back(GenerateGroup{scope, name, {}});
        return generateGroups_.size() - 1;
    }

    void Graph::addGenerateGroupSymbol(std::size_t group, SymbolId symbol)
    {
        owner_->touch();
        compacted_ = false;
        if (group >= generateGroups_.size())
        {
            throw std::runtime_error("Generate group index out of range");
        }
        if (!symbol.valid())
        {
            throw std::runtime_error("Generate group symbol is invalid");
        }
        if (!symbols_.valid(symbol))
        {
            throw std::runtime_error("Generate group symbol is not in the graph symbol table");
        }
        generateGroups_[group].symbols.push_back(symbol);
        auto& memberships = generateGroupsBySymbol_[symbol.value];
        if (std::find(memberships.begin(), memberships.end(), group) == memberships.end())
            memberships.push_back(group);
    }

    const std::vector<Graph::GenerateGroup>& Graph::generateGroups() const noexcept
    {
        return generateGroups_;
    }

    std::vector<std::string> Graph::validateDeclaredSymbols() const
    {
        std::vector<std::string> issues;
        auto memberText = [&](SymbolId sym) -> std::string
        {
            if (sym.valid() && symbols_.valid(sym))
            {
                return std::string(symbolText(sym));
            }
            return std::string("<invalid>");
        };
        auto checkMember = [&](SymbolId sym, std::string_view prefix)
        {
            if (!sym.valid() || !symbols_.valid(sym) ||
                (!findValue(sym).valid() && !findOperation(sym).valid()))
            {
                issues.push_back(std::string(prefix) + memberText(sym));
            }
        };
        for (const SymbolId sym : declaredSymbols_)
        {
            checkMember(sym, "declared:");
        }
        for (const GenerateGroup& group : generateGroups_)
        {
            if (!group.scope.valid() || !symbols_.valid(group.scope))
            {
                issues.push_back("generateGroupScope:" + memberText(group.scope));
            }
            if (!group.name.valid() || !symbols_.valid(group.name))
            {
                issues.push_back("generateGroupName:" + memberText(group.name));
            }
            for (const SymbolId sym : group.symbols)
            {
                checkMember(sym, "generateGroup:");
            }
        }
        return issues;
    }

    void Graph::removeSymbolFromGenerateGroups(SymbolId sym) noexcept
    {
        if (!sym.valid())
        {
            return;
        }
        const auto found = generateGroupsBySymbol_.find(sym.value);
        if (found == generateGroupsBySymbol_.end()) return;
        for (const auto index : found->second)
        {
            std::vector<SymbolId>& symbols = generateGroups_[index].symbols;
            symbols.erase(std::remove(symbols.begin(), symbols.end(), sym), symbols.end());
        }
        generateGroupsBySymbol_.erase(found);
    }

    void Graph::compact()
    {
        compactImpl(true);
    }

    void Graph::compactForRewrite()
    {
        compactImpl(false);
    }

    void Graph::compactImpl(bool sortPorts)
    {
        preparedFlattenFreeze_.reset();
        if (compacted_) return;
        owner_->touch();
        compacted_ = false;
        if (!semanticBindings_.empty() || !semanticBoundaryUses_.empty()) {
            std::unordered_map<uint32_t, uint32_t> values;
            std::unordered_map<uint32_t, uint32_t> operations;
            for (const auto& binding : semanticBindings_) {
                if (binding.value) values.emplace(binding.value.index, 0);
                if (binding.operation) operations.emplace(binding.operation.index, 0);
            }
            for (const auto &use : semanticBoundaryUses_) {
                if (!use.source || !use.target) continue;
                if (use.value) values.emplace(use.value.index, 0);
                if (use.user) operations.emplace(use.user.index, 0);
            }
            uint32_t next = 0;
            for (const auto value : this->values()) {
                ++next;
                if (auto found = values.find(value.index); found != values.end()) found->second = next;
            }
            next = 0;
            for (const auto operation : this->operations()) {
                ++next;
                if (auto found = operations.find(operation.index); found != operations.end()) found->second = next;
            }
            for (auto& binding : semanticBindings_) {
                if (binding.value) binding.value.index = values.at(binding.value.index);
                if (binding.operation) binding.operation.index = operations.at(binding.operation.index);
            }
            for (auto &use : semanticBoundaryUses_) {
                if (!use.source || !use.target) continue;
                if (use.value) use.value.index = values.at(use.value.index);
                if (use.user) use.user.index = operations.at(use.user.index);
            }
            semanticBoundaryIndexMask_ = 0;
            semanticBindingIndexValid_ = false;
            semanticBindingValues_.clear();
            semanticBindingOps_.clear();
            semanticBindingNodes_.clear();
        }
        store_->compactImpl(sortPorts);
        if (semanticTree_) {
            semanticTree_->clearMembers();
            for (const auto value : values())
                for (const auto id : valueSemanticIds(value))
                    semanticTree_->addAnchor(id, {value.index, value.generation});
            for (const auto op : operations())
                for (const auto id : opSemanticIds(op))
                    semanticTree_->addOperation(id, {op.index, op.generation});
        }
        ++srcLocEpoch_;
        compacted_ = sortPorts;

    }

    void Graph::compactForFlatten()
    {
        if (compacted_) return;
        compact();
        preparedFlattenFreeze_ = mutationEpoch_;
    }

    bool Graph::consumePreparedFlattenFreeze() noexcept
    {
        const bool prepared = compacted_ && preparedFlattenFreeze_ == mutationEpoch_;
        preparedFlattenFreeze_.reset();
        return prepared;
    }


    void Graph::freeze()
    {
        compact();
    }

    GraphStore::Stats Graph::payloadStats() const noexcept { return store_->stats(); }


    std::span<const OperationId> Graph::operations() const { return store_->operations(); }

    std::span<const ValueId> Graph::values() const { return store_->values(); }

    std::span<const Port> Graph::inputPorts() const { return store_->inputPorts_; }

    std::span<const Port> Graph::outputPorts() const { return store_->outputPorts_; }

    std::span<const InoutPort> Graph::inoutPorts() const { return store_->inoutPorts_; }

    ValueId Graph::createValue(SymbolId symbol, int32_t width, bool isSigned, ValueType type,
                               std::span<const int64_t> shape, LogicDomain domain)
    {
        GraphStore &builder = mutableStore();
        ValueId id = builder.addValue(symbol, width, isSigned, type, shape, domain);
        return id;
    }

    ValueId Graph::createValue(int32_t width, bool isSigned, ValueType type,
                               std::span<const int64_t> shape, LogicDomain domain)
    {
        return createValue(makeInternalValSym(), width, isSigned, type, shape, domain);
    }

    ValueId Graph::createValue(SymbolId symbol, const LogicalType& type)
    {
        return createValue(symbol, type.valueWidth(), type.isSigned, type.kind, type.shape, type.domain);
    }

    ValueId Graph::createValue(const LogicalType& type)
    {
        return createValue(makeInternalValSym(), type);
    }

    OperationId Graph::createOperation(OperationKind kind, SymbolId symbol)
    {
        GraphStore &builder = mutableStore();
        OperationId id = builder.addOp(kind, symbol);
        return id;
    }

    OperationId Graph::createOperation(OperationKind kind)
    {
        return createOperation(kind, makeInternalOpSym());
    }

    ValueId Graph::createTemporaryValue(SymbolId symbol, int32_t width, bool isSigned,
                                        ValueType type, std::span<const int64_t> shape,
                                        LogicDomain domain)
    {
        // The symbol overload is useful to block import callers that already
        // have a semantic symbol.  Ordinary temporary construction passes an
        // invalid symbol and therefore performs no string-table work.
        GraphStore &builder = mutableStore();
        return builder.addValue(symbol, width, isSigned, type, shape, domain, true);
    }

    ValueId Graph::createTemporaryValue(int32_t width, bool isSigned, ValueType type,
                                        std::span<const int64_t> shape, LogicDomain domain)
    {
        return createTemporaryValue(SymbolId::invalid(), width, isSigned, type, shape, domain);
    }

    ValueId Graph::createTemporaryValue(SymbolId symbol, const LogicalType& type)
    {
        return createTemporaryValue(symbol, type.valueWidth(), type.isSigned, type.kind, type.shape, type.domain);
    }

    ValueId Graph::createTemporaryValue(const LogicalType& type)
    {
        return createTemporaryValue(SymbolId::invalid(), type);
    }

    OperationId Graph::createTemporaryOperation(OperationKind kind)
    {
        GraphStore &builder = mutableStore();
        return builder.addOp(kind, SymbolId::invalid(), true);
    }

    namespace {

        std::string generatedDisplayName(const Graph& graph, std::string_view prefix, uint32_t index)
        {
            std::string base;
            base.reserve(prefix.size() + 24);
            base.append(prefix);
            base.push_back('_');
            base.append(std::to_string(index));
            std::string candidate = base;
            uint32_t suffix = 0;
            while (graph.lookupSymbol(candidate).valid()) {
                candidate = base;
                candidate.push_back('_');
                candidate.append(std::to_string(++suffix));
            }
            return candidate;
        }

    }

    std::string Graph::valueDisplayName(ValueId value) const
    {
        const auto symbol = valueSymbol(value);
        if (symbol.valid()) return std::string(symbolText(symbol));
        if (value.graph != graphId_ || !value.valid()) return {};
        return generatedDisplayName(*this, "tmp_val", value.index);
    }

    std::string Graph::operationDisplayName(OperationId op) const
    {
        const auto symbol = operationSymbol(op);
        if (symbol.valid()) return std::string(symbolText(symbol));
        if (op.graph != graphId_ || !op.valid()) return {};
        return generatedDisplayName(*this, "tmp_op", op.index);
    }

    void Graph::materializeInternalSymbols()
    {
        // Materialization is deliberately a boundary operation.  Allocate all
        // names before mutating rows so a collision cannot leave a half named
        // graph behind after a caller catches an exception.
        std::vector<std::pair<ValueId, SymbolId>> values;
        std::vector<std::pair<OperationId, SymbolId>> operations;
        values.reserve(store_->values_.size());
        operations.reserve(store_->operations_.size());
        for (const auto value : this->values()) {
            if (valueSymbol(value).valid()) continue;
            const auto name = valueDisplayName(value);
            const auto symbol = internSymbol(name);
            if (!symbol.valid()) throw std::runtime_error("Failed to materialize temporary value symbol");
            values.emplace_back(value, symbol);
        }
        for (const auto op : this->operations()) {
            if (operationSymbol(op).valid()) continue;
            const auto name = operationDisplayName(op);
            const auto symbol = internSymbol(name);
            if (!symbol.valid()) throw std::runtime_error("Failed to materialize temporary operation symbol");
            operations.emplace_back(op, symbol);
        }
        for (const auto [value, symbol] : values) setValueSymbol(value, symbol);
        for (const auto [op, symbol] : operations) setOpSymbol(op, symbol);
    }

    void Graph::appendValueBlock(const Graph& source, std::span<const ValueId> sourceValues,
                                  std::span<const SymbolId> symbols, std::span<ValueId> output,
                                  SrcLocImportContext& context, std::size_t threads,
                                  bool retainSourceColumns, BlockScratch* scratch)
    {
        if (this == &source) throw std::invalid_argument("cannot append a graph block to itself");
        const std::size_t count = sourceValues.size();
        if (symbols.size() != count || output.size() != count)
            throw std::invalid_argument("value block column lengths differ");
        auto& target = *store_;
        const auto& input = *source.store_;
        const std::size_t base = target.values_.size();
        if (count > std::numeric_limits<uint32_t>::max() - base)
            throw std::length_error("value block ID capacity");
        const std::size_t symbolCount = static_cast<std::size_t>(
            std::count_if(symbols.begin(), symbols.end(), [](SymbolId symbol) { return symbol.valid(); }));
        slang::flat_hash_set<uint32_t, std::hash<uint32_t>> bindings;
        bindings.reserve(symbolCount);
        BlockScratch local;
        auto& buffers = scratch ? *scratch : local;
        auto& rows = buffers.rows;
        rows.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            rows[i] = input.valueIndex(sourceValues[i]);
            if (!input.values_[rows[i]].alive) throw std::runtime_error("ValueId refers to erased value");
            if (symbols[i].valid()) target.validateSymbol(symbols[i], "Value");
            if (symbols[i].valid() &&
                (target.symbolBinding(symbols[i]) || !bindings.insert(symbols[i].value).second))
                throw std::invalid_argument("value block symbol already bound");
        }
        if (!count) return;
        mutableStore();
        prepareSrcLocImport(source, context);
        auto& locations = buffers.locations;
        const bool hasLocations = input.srcLocs_.size() > 1;
        if (hasLocations) {
            locations.resize(count);
            for (std::size_t i = 0; i < count; ++i) {
                const auto id = input.values_.srcLoc_[rows[i]];
                locations[i] = !id ? 0 : id < context.records_.size() && context.records_[id]
                    ? context.records_[id] : importPreparedSrcLoc(source, id, context);
            }
        }
        auto& shapes = buffers.shapes;
        const bool hasShapes = input.topology_->shapes.ranges.size() > 1;
        if (hasShapes) {
            shapes.resize(count);
            auto& shapeMap = buffers.shapeMap;
            shapeMap.assign(input.topology_->shapes.ranges.size(), 0);
            for (std::size_t i = 0; i < count; ++i) {
                const auto shape = input.values_.shape_[rows[i]];
                if (shape && !shapeMap[shape])
                    shapeMap[shape] = target.topology_->shapes.intern(input.topology_->shapes.shape(shape));
                shapes[i] = shapeMap[shape];
            }
        }
        target.reserveValues(base + count);
        auto& values = target.values_;
        const std::size_t size = base + count;
        values.symbol_.resize(size);
        if (retainSourceColumns) {
            auto& sourceColumns = source.store_->values_;
            values.width_.appendSharedRowsFrom(sourceColumns.width_, rows);
            values.isSigned_.appendSharedRowsFrom(sourceColumns.isSigned_, rows);
            values.type_.appendSharedRowsFrom(sourceColumns.type_, rows);
            values.domain_.appendSharedRowsFrom(sourceColumns.domain_, rows);
        } else {
            values.width_.resize(size);
            values.isSigned_.resize(size);
            values.type_.resize(size);
            values.domain_.resize(size);
        }
        values.shape_.resize(size);
        values.isInput_.resize(size, 0);
        values.isOutput_.resize(size, 0);
        values.isInout_.resize(size, 0);
        values.definingOp_.resize(size);
        values.srcLoc_.resize(size);
        values.semantics_.resize(size);
        values.alive_.resize(size, 1);
        target.valueUsers_.resize(size);
        target.liveValues_.resize(target.liveValues_.size() + count);
        const std::size_t liveBase = target.liveValues_.size() - count;
        for (std::size_t i = 0; i < count; ++i)
            if (symbols[i].valid())
                target.bindSymbol(symbols[i], GraphStore::SymbolKind::kValue,
                                  static_cast<uint32_t>(base + i + 1), "Value");
        fillBlockRows(count, threads, [&](std::size_t begin, std::size_t end) {
            for (std::size_t i = begin; i < end; ++i) {
                const std::size_t from = rows[i], to = base + i;
                values.symbol_[to] = symbols[i];
                if (!retainSourceColumns) {
                    values.width_[to] = input.values_.width_[from];
                    values.isSigned_[to] = input.values_.isSigned_[from];
                    values.type_[to] = input.values_.type_[from];
                    values.domain_[to] = input.values_.domain_[from];
                }
                if (hasShapes) values.shape_[to] = shapes[i];
                if (hasLocations) values.srcLoc_[to] = locations[i];
                target.valueUsers_[to].bind(target.topology_->users);
                const ValueId id{static_cast<uint32_t>(to + 1), 0, graphId_};
                output[i] = target.liveValues_[liveBase + i] = id;
            }
        });
        if (detail::graphProfileEnabled()) {
            profileCounters.valueAllocations.fetch_add(count, std::memory_order_relaxed);
            for (std::size_t row : rows) {
                const auto recordId = input.values_.srcLoc_[row];
                if (!recordId) continue;
                const auto& loc = input.srcLoc(recordId);
                profileCounters.srcLocWrites.fetch_add(1, std::memory_order_relaxed);
                profileCounters.srcLocBytes.fetch_add(input.string(loc.file).size() + input.string(loc.origin).size() +
                    input.string(loc.pass).size() + input.string(loc.note).size(), std::memory_order_relaxed);
            }
        }
    }

    void Graph::appendOperationBlock(const Graph& source, std::span<const OperationId> sourceOps,
                                      std::span<const SymbolId> symbols, std::span<OperationId> output,
                                      SrcLocImportContext& context, std::size_t threads,
                                      bool retainSourceColumns, BlockScratch* scratch)
    {
        if (this == &source) throw std::invalid_argument("cannot append a graph block to itself");
        const std::size_t count = sourceOps.size();
        if (symbols.size() != count || output.size() != count)
            throw std::invalid_argument("operation block column lengths differ");
        auto& target = *store_;
        const auto& input = *source.store_;
        const std::size_t base = target.operations_.size();
        if (count > std::numeric_limits<uint32_t>::max() - base)
            throw std::length_error("operation block ID capacity");
        const std::size_t symbolCount = static_cast<std::size_t>(
            std::count_if(symbols.begin(), symbols.end(), [](SymbolId symbol) { return symbol.valid(); }));
        slang::flat_hash_set<uint32_t, std::hash<uint32_t>> bindings;
        bindings.reserve(symbolCount);
        BlockScratch local;
        auto& buffers = scratch ? *scratch : local;
        auto& rows = buffers.rows;
        rows.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            rows[i] = input.opIndex(sourceOps[i]);
            if (!input.operations_[rows[i]].alive) throw std::runtime_error("OperationId refers to erased operation");
            if (symbols[i].valid()) target.validateSymbol(symbols[i], "Operation");
            if (symbols[i].valid() &&
                (target.symbolBinding(symbols[i]) || !bindings.insert(symbols[i].value).second))
                throw std::invalid_argument("operation block symbol already bound");
        }
        if (!count) return;
        mutableStore();
        prepareSrcLocImport(source, context);
        auto& locations = buffers.locations;
        const bool hasLocations = input.srcLocs_.size() > 1;
        if (hasLocations) {
            locations.resize(count);
            for (std::size_t i = 0; i < count; ++i) {
                const auto id = input.operations_.srcLoc_[rows[i]];
                locations[i] = !id ? 0 : id < context.records_.size() && context.records_[id]
                    ? context.records_[id] : importPreparedSrcLoc(source, id, context);
            }
        }
        target.reserveOperations(base + count);
        auto& operations = target.operations_;
        const std::size_t size = base + count;
        if (retainSourceColumns)
            operations.kind_.appendSharedRowsFrom(source.store_->operations_.kind_, rows);
        else operations.kind_.resize(size);
        operations.symbol_.resize(size);
        operations.operands_.resize(size);
        operations.operandUseIndices_.resize(size);
        operations.results_.resize(size);
        operations.attrs_.resize(size);
        operations.srcLoc_.resize(size);
        operations.semantics_.resize(size);
        operations.alive_.resize(size, 1);
        target.liveOperations_.resize(target.liveOperations_.size() + count);
        const std::size_t liveBase = target.liveOperations_.size() - count;
        for (std::size_t i = 0; i < count; ++i)
            if (symbols[i].valid())
                target.bindSymbol(symbols[i], GraphStore::SymbolKind::kOperation,
                                  static_cast<uint32_t>(base + i + 1), "Operation");
        fillBlockRows(count, threads, [&](std::size_t begin, std::size_t end) {
            for (std::size_t i = begin; i < end; ++i) {
                const std::size_t to = base + i;
                if (!retainSourceColumns) operations.kind_[to] = input.operations_.kind_[rows[i]];
                operations.symbol_[to] = symbols[i];
                if (hasLocations) operations.srcLoc_[to] = locations[i];
                operations.operands_[to].bind(target.topology_->operands);
                operations.operandUseIndices_[to].bind(target.topology_->operandUseIndices);
                operations.results_[to].bind(target.topology_->results);
                operations.attrs_[to].bind(target.topology_->attrs);
                const OperationId id{static_cast<uint32_t>(to + 1), 0, graphId_};
                output[i] = target.liveOperations_[liveBase + i] = id;
            }
        });
        if (detail::graphProfileEnabled()) {
            profileCounters.operationAllocations.fetch_add(count, std::memory_order_relaxed);
            for (std::size_t row : rows) {
                const auto recordId = input.operations_.srcLoc_[row];
                if (!recordId) continue;
                const auto& loc = input.srcLoc(recordId);
                profileCounters.srcLocWrites.fetch_add(1, std::memory_order_relaxed);
                profileCounters.srcLocBytes.fetch_add(input.string(loc.file).size() + input.string(loc.origin).size() +
                    input.string(loc.pass).size() + input.string(loc.note).size(), std::memory_order_relaxed);
            }
        }
    }

    namespace {
        template<class Id>
        bool strictlyIncreasing(std::span<const Id> ids)
        {
            for (std::size_t i = 1; i < ids.size(); ++i)
                if (ids[i - 1].index >= ids[i].index) return false;
            return true;
        }
    }

    void Graph::setOperationBlockEdges(std::span<const OperationId> ops,
                                        std::span<const uint32_t> operandOffsets,
                                        std::span<const ValueId> operands,
                                        std::span<const uint32_t> resultOffsets,
                                        std::span<const ValueId> results)
    {
        const auto validateOffsets = [&](auto offsets, std::size_t count) {
            if (offsets.size() != ops.size() + 1 || offsets.front() != 0 ||
                offsets.back() != count || !std::is_sorted(offsets.begin(), offsets.end()))
                throw std::invalid_argument("invalid operation block edge offsets");
        };
        validateOffsets(operandOffsets, operands.size());
        validateOffsets(resultOffsets, results.size());
        auto& target = *store_;
        slang::flat_hash_set<uint32_t, std::hash<uint32_t>> definitions;
        slang::flat_hash_set<uint32_t, std::hash<uint32_t>> operations;
        // A monotone range proves uniqueness without a temporary hash table.
        const bool orderedOps = strictlyIncreasing(ops);
        const bool orderedResults = strictlyIncreasing(results);
        if (!orderedResults) definitions.reserve(results.size());
        if (!orderedOps) operations.reserve(ops.size());
        for (OperationId op : ops) {
            const auto row = target.operations_[target.opIndex(op)];
            if (!row.alive) throw std::runtime_error("OperationId refers to erased operation");
            if (!orderedOps && !operations.insert(op.index).second)
                throw std::invalid_argument("duplicate operation in block edges");
            if (!row.operands.empty() || !row.results.empty())
                throw std::invalid_argument("operation block edges already set");
        }
        for (ValueId value : operands)
            if (!target.values_.alive_[target.valueIndex(value)])
                throw std::runtime_error("ValueId refers to erased value");
        for (ValueId value : results) {
            const auto row = target.liveValueRow(value);
            if (target.values_.definingOp_[row].valid() || (!orderedResults && !definitions.insert(value.index).second))
                throw std::invalid_argument("operation block result already has defining op");
        }
        if (ops.empty()) return;
        mutableStore();
        auto& pools = *target.topology_;
        std::vector<ValueId> savedOperands, savedResults;
        const auto borrows = [](std::span<const ValueId> input, const std::vector<ValueId>& pool) {
            const std::less<const ValueId*> before;
            return !input.empty() && !pool.empty() && !before(input.data(), pool.data()) &&
                before(input.data(), pool.data() + pool.size());
        };
        // Public callers may copy existing edges in this target. Snapshot only
        // that alias case before range-insert reallocates the underlying pool.
        if (borrows(operands, pools.operands) || borrows(operands, pools.results)) {
            savedOperands.assign(operands.begin(), operands.end());
            operands = savedOperands;
        }
        if (borrows(results, pools.operands) || borrows(results, pools.results)) {
            savedResults.assign(results.begin(), results.end());
            results = savedResults;
        }
        const std::size_t operandBase = pools.operands.size(), resultBase = pools.results.size();
        pools.operands.insert(pools.operands.end(), operands.begin(), operands.end());
        pools.results.insert(pools.results.end(), results.begin(), results.end());
        for (std::size_t i = 0; i < ops.size(); ++i) {
            auto row = target.operations_[ops[i].index - 1];
            row.operands.bindSlice(pools.operands, operandBase + operandOffsets[i],
                                   operandOffsets[i + 1] - operandOffsets[i]);
            row.results.bindSlice(pools.results, resultBase + resultOffsets[i],
                                  resultOffsets[i + 1] - resultOffsets[i]);
            for (ValueId result : row.results) {
                const auto index = result.index - 1;
                target.values_.definingOp_[index] = ops[i];
                // addResult inherits an operation's provenance when the value
                // has none. Bulk definition publication preserves that rule.
                if (!target.values_.srcLoc_[index] && row.srcLoc)
                    target.values_.srcLoc_[index] = row.srcLoc;
            }
        }
    }

    void Graph::setOperationBlockResults(std::span<const OperationId> ops,
                                          std::span<const uint32_t> resultOffsets,
                                          std::span<const ValueId> results)
    {
        const std::vector<uint32_t> noOperands(ops.size() + 1, 0);
        setOperationBlockEdges(ops, noOperands, {}, resultOffsets, results);
    }

    void Graph::setOperationBlockOperands(std::span<const OperationId> ops,
                                           std::span<const uint32_t> operandOffsets,
                                           std::span<const ValueId> operands)
    {
        if (operandOffsets.size() != ops.size() + 1 || operandOffsets.front() != 0 ||
            operandOffsets.back() != operands.size() ||
            !std::is_sorted(operandOffsets.begin(), operandOffsets.end()))
            throw std::invalid_argument("invalid operation block edge offsets");
        auto& target = *store_;
        slang::flat_hash_set<uint32_t, std::hash<uint32_t>> seen;
        const bool ordered = strictlyIncreasing(ops);
        if (!ordered) seen.reserve(ops.size());
        for (OperationId op : ops) {
            const auto row = target.operations_[target.opIndex(op)];
            if (!row.alive) throw std::runtime_error("OperationId refers to erased operation");
            if (!ordered && !seen.insert(op.index).second)
                throw std::invalid_argument("duplicate operation in block edges");
            if (!row.operands.empty()) throw std::invalid_argument("operation block operands already set");
        }
        for (ValueId value : operands)
            if (!target.values_[target.valueIndex(value)].alive)
                throw std::runtime_error("ValueId refers to erased value");
        if (ops.empty()) return;
        auto& pool = target.topology_->operands;
        std::vector<ValueId> saved;
        const std::less<const ValueId*> before;
        if (!operands.empty() && !pool.empty() && !before(operands.data(), pool.data()) &&
            before(operands.data(), pool.data() + pool.size())) {
            saved.assign(operands.begin(), operands.end());
            operands = saved;
        }
        mutableStore();
        const std::size_t base = pool.size();
        pool.insert(pool.end(), operands.begin(), operands.end());
        for (std::size_t i = 0; i < ops.size(); ++i)
            target.operations_[ops[i].index - 1].operands.bindSlice(pool, base + operandOffsets[i],
                operandOffsets[i + 1] - operandOffsets[i]);
    }

    void Graph::consumeBlockTopology(Graph& source, std::span<const TopologyBlock> blocks,
                                      std::span<const ValueId> mappedValues)
    {
        if (&source == this || source.owner_->findGraph(source.symbol_) != &source)
            throw std::invalid_argument("topology source must be a distinct published graph");
        auto& input = *source.store_;
        auto& target = *store_;
        auto& fromPools = *input.topology_;
        auto& toPools = *target.topology_;
        const auto ownedPool = [&](const std::vector<ValueId>* pool) {
            if (pool == &fromPools.operands || pool == &fromPools.results) return true;
            return std::any_of(fromPools.retainedEdges.begin(), fromPools.retainedEdges.end(),
                [&](const auto& owned) { return owned.get() == pool; });
        };
        slang::flat_hash_set<uint32_t, std::hash<uint32_t>> sources, destinations;
        std::size_t rows = 0;
        bool ordered = true;
        uint32_t lastSource = 0, lastTarget = 0;
        for (const auto& block : blocks) {
            rows += block.sourceOps.size();
            if (!ordered || block.sourceOps.empty() || block.targetOps.empty()) continue;
            ordered = block.sourceOps.front().index > lastSource && block.targetOps.front().index > lastTarget &&
                      strictlyIncreasing(block.sourceOps) && strictlyIncreasing(block.targetOps);
            lastSource = block.sourceOps.back().index;
            lastTarget = block.targetOps.back().index;
        }
        if (!ordered) {
            sources.reserve(rows);
            destinations.reserve(rows);
        }
        for (const auto& block : blocks) {
            if (block.sourceOps.size() != block.targetOps.size())
                throw std::invalid_argument("topology block column lengths differ");
            for (std::size_t i = 0; i < block.sourceOps.size(); ++i) {
                const auto from = input.operations_[input.opIndex(block.sourceOps[i])];
                const auto to = target.operations_[target.opIndex(block.targetOps[i])];
                if (!from.alive || !to.alive)
                    throw std::runtime_error("OperationId refers to erased operation");
                if (!ordered && (!sources.insert(block.sourceOps[i].index).second ||
                                 !destinations.insert(block.targetOps[i].index).second))
                    throw std::invalid_argument("duplicate operation in topology blocks");
                if (!to.operands.empty() || to.results.size() != from.results.size())
                    throw std::invalid_argument("topology target requires empty operands and published results");
                if (!ownedPool(from.operands.backingPool()) || !ownedPool(from.results.backingPool()))
                    throw std::invalid_argument("topology slice has no source owner");
                for (ValueId value : from.operands) {
                    if (!input.values_.alive_[input.valueIndex(value)] || value.index >= mappedValues.size())
                        throw std::invalid_argument("invalid topology source value");
                    const auto mapped = mappedValues[value.index];
                    if (!target.values_.alive_[target.valueIndex(mapped)])
                        throw std::runtime_error("ValueId refers to erased value");
                }
            }
        }
        // Allocate everything that can fail before consuming the source. The
        // vector objects stay at stable addresses for their PoolVector slices.
        const std::string sourceName = source.symbol_;
        Design* sourceOwner = source.owner_;
        auto operands = std::make_unique<std::vector<ValueId>>();
        auto results = std::make_unique<std::vector<ValueId>>();
        toPools.retainedEdges.reserve(toPools.retainedEdges.size() + fromPools.retainedEdges.size() + 2);
        mutableStore();
        *operands = std::move(fromPools.operands);
        *results = std::move(fromPools.results);
        const auto relocatePool = [&](const std::vector<ValueId>* pool) -> std::vector<ValueId>& {
            if (pool == &fromPools.operands) return *operands;
            if (pool == &fromPools.results) return *results;
            return *const_cast<std::vector<ValueId>*>(pool);
        };
        for (const auto& block : blocks) {
            for (std::size_t i = 0; i < block.sourceOps.size(); ++i) {
                const auto fromIndex = block.sourceOps[i].index - 1;
                const auto toIndex = block.targetOps[i].index - 1;
                const auto& fromOperands = input.operations_.operands_[fromIndex];
                const auto& fromResults = input.operations_.results_[fromIndex];
                auto& toOperands = target.operations_.operands_[toIndex];
                auto& toResults = target.operations_.results_[toIndex];
                auto& operandPool = relocatePool(fromOperands.backingPool());
                auto& resultPool = relocatePool(fromResults.backingPool());
                for (std::size_t j = 0; j < fromOperands.size(); ++j) {
                    auto& value = operandPool[fromOperands.offset() + j];
                    value = mappedValues[value.index];
                }
                // Definitions were published before union-find resolved port
                // aliases. Preserve those result IDs; only uses follow roots.
                std::copy(toResults.begin(), toResults.end(), resultPool.begin() + fromResults.offset());
                toOperands.bindSlice(operandPool, fromOperands.offset(), fromOperands.size());
                toResults.bindSlice(resultPool, fromResults.offset(), fromResults.size());
            }
        }
        toPools.retainedEdges.push_back(std::move(operands));
        toPools.retainedEdges.push_back(std::move(results));
        for (auto& pool : fromPools.retainedEdges) toPools.retainedEdges.push_back(std::move(pool));
        sourceOwner->deleteGraph(sourceName);
    }

    void Graph::rebuildUseLists()
    {
        auto& target = *store_;
        std::vector<std::size_t> counts(target.values_.size(), 0);
        std::size_t edges = 0;
        for (OperationId op : target.operations()) {
            for (ValueId value : target.operations_[op.index - 1].operands) {
                const auto row = target.valueIndex(value);
                if (!target.values_.alive_[row]) throw std::runtime_error("ValueId refers to erased value");
                ++counts[row];
                ++edges;
            }
        }
        auto& pools = *target.topology_;
        pools.users.resize(edges);
        pools.operandUseIndices.resize(edges);
        mutableStore();
        std::size_t offset = 0;
        for (std::size_t i = 0; i < counts.size(); ++i) {
            target.valueUsers_[i].bindSlice(pools.users, offset, counts[i]);
            offset += counts[i];
            counts[i] = 0;
        }
        offset = 0;
        for (OperationId op : target.operations()) {
            auto row = target.operations_[op.index - 1];
            row.operandUseIndices.bindSlice(pools.operandUseIndices, offset, row.operands.size());
            offset += row.operands.size();
            for (std::size_t i = 0; i < row.operands.size(); ++i) {
                const std::size_t value = row.operands[i].index - 1;
                const std::size_t local = counts[value]++;
                row.operandUseIndices[i] = local;
                target.valueUsers_[value][local] = ValueUser{op, static_cast<uint32_t>(i)};
            }
        }
    }

    void Graph::prepareBlockImport(const Graph& source, BlockImportContext& context,
                                    SrcLocImportContext& locations)
    {
        if (this == &source) throw std::invalid_argument("cannot import a graph block from itself");
        const bool changed = !context.prepared_ ||
            context.source_.owner_before(source.store_) || source.store_.owner_before(context.source_) ||
            context.target_.owner_before(store_) || store_.owner_before(context.target_) ||
            context.sourceEpoch_ != source.srcLocEpoch_ || context.targetEpoch_ != srcLocEpoch_ ||
            context.sourceMutation_ != source.mutationEpoch_;
        if (!changed) return;
        context.prepared_ = false;
        auto& target = mutableStore();
        const auto& input = *source.store_;
        context.strings_ = std::make_shared<std::vector<GraphPayload::StringId>>(
            input.GraphPayload::stats().strings + 1, 0);
        const auto remapString = [&](GraphPayload::StringId id) {
            if (!id || (id & SharedAttributeKey)) return id;
            auto& mapped = (*context.strings_)[id];
            if (!mapped) mapped = target.stringPool_->intern(input.string(id));
            return mapped;
        };
        const auto capacity = [](std::size_t base, std::size_t count) {
            if (base > std::numeric_limits<uint32_t>::max() ||
                count > std::numeric_limits<uint32_t>::max() - base)
                throw std::length_error("block payload pool capacity");
        };
        const bool compactSource = source.frozen();
        std::size_t liveAttributes = input.attrKeys_.size() - 1;
        if (compactSource) {
            std::vector<GraphPayload::RecordId>().swap(context.attributeIndices_);
        } else {
            context.attributeIndices_.assign(input.attrKeys_.size(), 0);
            liveAttributes = 0;
            for (const auto operation : source.operations()) {
                for (const auto id : input.operations_.attrs_[operation.index - 1]) {
                    auto& index = context.attributeIndices_.at(id);
                    if (!id) throw std::invalid_argument("invalid source attribute record");
                    if (!index) { index = 1; ++liveAttributes; }
                }
            }
        }
        context.attributes_.resize(liveAttributes + 1);
        struct Coverage {
            std::size_t end = 0;
            bool complete = true;
            void include(GraphPayload::Slice slice, std::size_t size) {
                if (slice.offset > size || slice.count > size - slice.offset)
                    throw std::out_of_range("block payload slice is out of range");
                if (!slice.count) return;
                if (slice.offset > end) complete = false;
                end = std::max(end, static_cast<std::size_t>(slice.offset) + slice.count);
            }
            bool covers(std::size_t size) const noexcept { return complete && end == size; }
        };
        Coverage intCoverage, doubleCoverage, bitCoverage, stringCoverage;
        std::size_t dense = 0;
        for (std::size_t i = 1; i < input.attrKeys_.size(); ++i) {
            if (!compactSource && !context.attributeIndices_[i]) continue;
            ++dense;
            if (!compactSource) context.attributeIndices_[i] = static_cast<uint32_t>(dense);
            auto record = input.attribute(static_cast<GraphPayload::RecordId>(i));
            record.key = remapString(record.key);
            switch (record.kind) {
            case AttrValueKind::String: record.payload = remapString(static_cast<uint32_t>(record.payload)); break;
            case AttrValueKind::BoolList:
                bitCoverage.include({record.slice.offset, static_cast<uint32_t>((static_cast<uint64_t>(record.slice.count) + 63) / 64)},
                    input.bitPayload_.size());
                break;
            case AttrValueKind::IntList: intCoverage.include(record.slice, input.int64Payload_.size()); break;
            case AttrValueKind::DoubleList: doubleCoverage.include(record.slice, input.doublePayload_.size()); break;
            case AttrValueKind::StringList: stringCoverage.include(record.slice, input.stringListPayload_.size()); break;
            default: break;
            }
            context.attributes_[dense] = record;
        }
        if (liveAttributes + 1 == input.attrKeys_.size())
            std::vector<GraphPayload::RecordId>().swap(context.attributeIndices_);

        // A compact or otherwise fully referenced pool keeps the existing
        // shared-buffer fast path. Raw builders import only referenced slices;
        // equal source slices share one relocation, including across instances.
        const bool allInts = intCoverage.covers(input.int64Payload_.size());
        const bool allDoubles = doubleCoverage.covers(input.doublePayload_.size());
        const bool allBits = bitCoverage.covers(input.bitPayload_.size());
        const bool allStrings = stringCoverage.covers(input.stringListPayload_.size());
        if (allInts) capacity(target.int64Payload_.size(), input.int64Payload_.size());
        if (allDoubles) capacity(target.doublePayload_.size(), input.doublePayload_.size());
        if (allBits) capacity(target.bitPayload_.size(), input.bitPayload_.size());
        if (allStrings) capacity(target.stringListPayload_.size(), input.stringListPayload_.size());
        const auto ints = allInts ? target.int64Payload_.share(input.int64Payload_) : 0;
        const auto doubles = allDoubles ? target.doublePayload_.share(input.doublePayload_) : 0;
        const auto bits = allBits ? target.bitPayload_.share(input.bitPayload_) : 0;
        const auto strings = target.stringListPayload_.size();
        if (allStrings) input.stringListPayload_.forEachSegment([&](std::size_t, std::span<const uint32_t> ids) {
            target.stringListPayload_.appendGenerated(ids.size(), [&](std::size_t i) { return remapString(ids[i]); });
        });
        std::unordered_map<uint64_t, uint32_t> intSlices, doubleSlices, bitSlices, stringSlices;
        const auto relocateSlice = [&](const auto& from, auto& to, auto& slices, GraphPayload::Slice slice) {
            if (!slice.count) return uint32_t{0};
            const uint64_t key = slice.offset | (static_cast<uint64_t>(slice.count) << 32);
            const auto [found, inserted] = slices.try_emplace(key);
            if (inserted) {
                capacity(to.size(), slice.count);
                found->second = static_cast<uint32_t>(to.append(from.slice(slice.offset, slice.count)));
            }
            return found->second;
        };
        for (std::size_t i = 1; i < context.attributes_.size(); ++i) {
            auto& record = context.attributes_[i];
            uint32_t offset = 0;
            switch (record.kind) {
            case AttrValueKind::BoolList:
                offset = allBits ? static_cast<uint32_t>(bits + record.slice.offset) :
                    relocateSlice(input.bitPayload_, target.bitPayload_, bitSlices,
                        GraphPayload::Slice{record.slice.offset, static_cast<uint32_t>((static_cast<uint64_t>(record.slice.count) + 63) / 64)});
                break;
            case AttrValueKind::IntList:
                offset = allInts ? static_cast<uint32_t>(ints + record.slice.offset) :
                    relocateSlice(input.int64Payload_, target.int64Payload_, intSlices, record.slice);
                break;
            case AttrValueKind::DoubleList:
                offset = allDoubles ? static_cast<uint32_t>(doubles + record.slice.offset) :
                    relocateSlice(input.doublePayload_, target.doublePayload_, doubleSlices, record.slice);
                break;
            case AttrValueKind::StringList:
                if (allStrings) offset = static_cast<uint32_t>(strings + record.slice.offset);
                else if (record.slice.count) {
                    const auto key = record.slice.offset | (static_cast<uint64_t>(record.slice.count) << 32);
                    const auto [found, inserted] = stringSlices.try_emplace(key);
                    if (inserted) {
                        const auto ids = input.stringListPayload_.slice(record.slice.offset, record.slice.count);
                        capacity(target.stringListPayload_.size(), ids.size());
                        found->second = static_cast<uint32_t>(target.stringListPayload_.appendGenerated(ids.size(),
                            [&](std::size_t index) { return remapString(ids[index]); }));
                    }
                    offset = found->second;
                }
                break;
            default: continue;
            }
            record.slice.offset = offset;
            record.payload = offset | (static_cast<uint64_t>(record.slice.count) << 32);
        }
        context.source_ = source.store_;
        context.target_ = store_;
        context.sourceEpoch_ = source.srcLocEpoch_;
        context.targetEpoch_ = srcLocEpoch_;
        context.sourceMutation_ = source.mutationEpoch_;
        context.prepared_ = true;

        // Source locations are imported on the actual live value/op copy.
        // Records belonging only to erased or overwritten rows never migrate.
        locations.records_.assign(input.srcLocs_.size(), 0);
        locations.source_ = source.store_;
        locations.target_ = store_;
        locations.sourceEpoch_ = source.srcLocEpoch_;
        locations.targetEpoch_ = srcLocEpoch_;
        locations.strings_.clear();
        locations.blockStrings_ = context.strings_;
    }

    void Graph::appendOperationBlockAttributes(const Graph& source,
                                               std::span<const OperationId> sourceOps,
                                               std::span<const OperationId> targetOps,
                                               BlockImportContext& context)
    {
        if (sourceOps.size() != targetOps.size())
            throw std::invalid_argument("attribute block column lengths differ");
        if (!context.prepared_ || context.source_.owner_before(source.store_) ||
            source.store_.owner_before(context.source_) || context.target_.owner_before(store_) ||
            store_.owner_before(context.target_) || context.sourceEpoch_ != source.srcLocEpoch_ ||
            context.targetEpoch_ != srcLocEpoch_ || context.sourceMutation_ != source.mutationEpoch_)
            throw std::invalid_argument("attribute block import context is stale");
        auto& target = *store_;
        const auto& input = *source.store_;
        std::size_t count = 0;
        slang::flat_hash_set<uint32_t, std::hash<uint32_t>> destinations;
        destinations.reserve(sourceOps.size());
        for (std::size_t i = 0; i < sourceOps.size(); ++i) {
            const auto from = input.operations_[input.opIndex(sourceOps[i])];
            const auto to = target.operations_[target.opIndex(targetOps[i])];
            if (!from.alive || !to.alive) throw std::runtime_error("OperationId refers to erased operation");
            if (!destinations.insert(targetOps[i].index).second)
                throw std::invalid_argument("duplicate operation in attribute block");
            if (!to.attrs.empty()) throw std::invalid_argument("operation block attributes already set");
            count += from.attrs.size();
        }
        if (count > std::numeric_limits<uint32_t>::max() - target.attrKeys_.size())
            throw std::length_error("attribute block record capacity");
        if (!count) return;
        mutableStore();
        const auto base = target.attrKeys_.size();
        target.attrKeys_.resize(base + count);
        target.attrTags_.resize(base + count);
        target.attrPayloads_.resize(base + count);
        auto& ids = target.topology_->attrs;
        const auto sliceBase = ids.size();
        ids.resize(sliceBase + count);
        std::size_t position = 0;
        for (std::size_t i = 0; i < sourceOps.size(); ++i) {
            const auto from = input.operations_[sourceOps[i].index - 1];
            auto to = target.operations_[targetOps[i].index - 1];
            to.attrs.bindSlice(ids, sliceBase + position, from.attrs.size());
            for (auto id : from.attrs) {
                const auto& record = context.attribute(id);
                target.attrKeys_[base + position] = record.key;
                target.attrTags_[base + position] = record.kind;
                target.attrPayloads_[base + position] = record.payload;
                ids[sliceBase + position] = static_cast<uint32_t>(base + position);
                ++position;
            }
        }
        if (detail::graphProfileEnabled()) {
            profileCounters.attributeWrites.fetch_add(count, std::memory_order_relaxed);
            uint64_t bytes = 0;
            for (OperationId op : sourceOps) for (auto attr : source.opAttrRange(op)) {
                bytes += attr.key().size();
                const auto value = attr.value();
                switch (value.kind()) {
                case AttrValueKind::Bool: bytes += sizeof(bool); break;
                case AttrValueKind::Int: bytes += sizeof(int64_t); break;
                case AttrValueKind::Double: bytes += sizeof(double); break;
                case AttrValueKind::String: bytes += value.asString().size(); break;
                case AttrValueKind::BoolList: bytes += value.asBoolList().size(); break;
                case AttrValueKind::IntList: bytes += value.asIntList().size_bytes(); break;
                case AttrValueKind::DoubleList: bytes += value.asDoubleList().size_bytes(); break;
                case AttrValueKind::StringList: for (auto text : value.asStringList()) bytes += text.size(); break;
                }
            }
            profileCounters.attributeBytes.fetch_add(bytes, std::memory_order_relaxed);
        }
    }

    void Graph::appendOperationBlocksAttributes(std::span<const OperationBlockImport> blocks,
                                                detail::BlockExecutor& executor)
    {
        struct Range {
            OperationBlockImport block;
            std::size_t recordBase;
            std::size_t sliceBase;
            std::size_t count;
        };
        std::vector<Range> ranges;
        ranges.reserve(blocks.size());
        auto& target = *store_;
        std::size_t records = 0;
        std::vector<uint8_t> destinations(target.operations_.size());
        for (const auto& block : blocks) {
            if (!block.source || !block.context || block.source == this ||
                block.sourceOps.size() != block.targetOps.size())
                throw std::invalid_argument("invalid operation attribute block");
            const auto& source = *block.source;
            const auto& context = *block.context;
            if (!context.prepared_ || context.source_.owner_before(source.store_) ||
                source.store_.owner_before(context.source_) || context.target_.owner_before(store_) ||
                store_.owner_before(context.target_) || context.sourceEpoch_ != source.srcLocEpoch_ ||
                context.targetEpoch_ != srcLocEpoch_ || context.sourceMutation_ != source.mutationEpoch_)
                throw std::invalid_argument("attribute block import context is stale");
            const auto& input = *source.store_;
            // Preflight all destinations in original order. Only the payload copy
            // runs in parallel, into disjoint preassigned record and slice ranges.
            constexpr std::size_t chunk = 16384;
            for (std::size_t start = 0; start < block.sourceOps.size(); start += chunk) {
                const auto length = std::min(chunk, block.sourceOps.size() - start);
                std::size_t count = 0;
                for (std::size_t i = start; i < start + length; ++i) {
                    const auto from = input.opIndex(block.sourceOps[i]);
                    const auto to = target.opIndex(block.targetOps[i]);
                    if (!input.operations_.alive_[from] || !target.operations_.alive_[to])
                        throw std::runtime_error("OperationId refers to erased operation");
                    if (!target.operations_.attrs_[to].empty())
                        throw std::invalid_argument("operation block attributes already set");
                    if (std::exchange(destinations[to], 1))
                        throw std::invalid_argument("duplicate operation in attribute blocks");
                    count += input.operations_.attrs_[from].size();
                }
                if (!count) continue;
                ranges.push_back({{block.source, block.sourceOps.subspan(start, length),
                                   block.targetOps.subspan(start, length), block.context},
                                  target.attrKeys_.size() + records, target.topology_->attrs.size() + records, count});
                records += count;
            }
        }
        if (records > std::numeric_limits<uint32_t>::max() - target.attrKeys_.size())
            throw std::length_error("attribute block record capacity");
        if (!records) return;
        mutableStore();
        target.attrKeys_.resize(target.attrKeys_.size() + records);
        target.attrTags_.resize(target.attrTags_.size() + records);
        target.attrPayloads_.resize(target.attrPayloads_.size() + records);
        target.topology_->attrs.resize(target.topology_->attrs.size() + records);
        for (const auto& range : ranges) {
            executor.submit([&, range] {
                const auto& block = range.block;
                const auto& input = *block.source->store_;
                std::size_t position = 0;
                auto& ids = target.topology_->attrs;
                for (std::size_t i = 0; i < block.sourceOps.size(); ++i) {
                    const auto& attrs = input.operations_.attrs_[block.sourceOps[i].index - 1];
                    if (attrs.empty()) continue;
                    auto& output = target.operations_.attrs_[block.targetOps[i].index - 1];
                    output.bindSlice(ids, range.sliceBase + position, attrs.size());
                    for (auto id : attrs) {
                        const auto& record = block.context->attribute(id);
                        const auto destination = range.recordBase + position;
                        target.attrKeys_[destination] = record.key;
                        target.attrTags_[destination] = record.kind;
                        target.attrPayloads_[destination] = record.payload;
                        ids[range.sliceBase + position] = static_cast<uint32_t>(destination);
                        ++position;
                    }
                }
                if (detail::graphProfileEnabled()) {
                    profileCounters.attributeWrites.fetch_add(range.count, std::memory_order_relaxed);
                    uint64_t bytes = 0;
                    for (OperationId op : block.sourceOps) for (auto attr : block.source->opAttrRange(op)) {
                        bytes += attr.key().size();
                        const auto value = attr.value();
                        switch (value.kind()) {
                        case AttrValueKind::Bool: bytes += sizeof(bool); break;
                        case AttrValueKind::Int: bytes += sizeof(int64_t); break;
                        case AttrValueKind::Double: bytes += sizeof(double); break;
                        case AttrValueKind::String: bytes += value.asString().size(); break;
                        case AttrValueKind::BoolList: bytes += value.asBoolList().size(); break;
                        case AttrValueKind::IntList: bytes += value.asIntList().size_bytes(); break;
                        case AttrValueKind::DoubleList: bytes += value.asDoubleList().size_bytes(); break;
                        case AttrValueKind::StringList: for (auto text : value.asStringList()) bytes += text.size(); break;
                        }
                    }
                    profileCounters.attributeBytes.fetch_add(bytes, std::memory_order_relaxed);
                }
            });
        }
        executor.wait();
    }

    void Graph::setOperationBlockAttr(std::span<const OperationId> ops, std::string_view key,
                                       AttrValueView value)
    {
        if (!value.valid()) throw std::invalid_argument("invalid attribute value view");
        if ((value.kind() == AttrValueKind::Double && !std::isfinite(value.asDouble())) ||
            (value.kind() == AttrValueKind::DoubleList &&
             std::any_of(value.asDoubleList().begin(), value.asDoubleList().end(),
                         [](double item) { return !std::isfinite(item); })))
            throw std::runtime_error("Attribute value must be JSON-serializable");
        for (OperationId op : ops)
            if (!store_->operations_[store_->opIndex(op)].alive)
                throw std::runtime_error("OperationId refers to erased operation");
        if (ops.empty()) return;
        auto& target = mutableStore();
        // Use one prototype payload, then duplicate only its fixed record.
        // Records must be private because replacing an attr edits it in place.
        const auto prototypeId = target.internAttribute(key, value);
        const auto prototype = target.attribute(prototypeId);
        uint64_t bytes = key.size();
        if (detail::graphProfileEnabled()) {
            switch (value.kind()) {
            case AttrValueKind::Bool: bytes += sizeof(bool); break;
            case AttrValueKind::Int: bytes += sizeof(int64_t); break;
            case AttrValueKind::Double: bytes += sizeof(double); break;
            case AttrValueKind::String: bytes += value.asString().size(); break;
            case AttrValueKind::BoolList: bytes += value.asBoolList().size(); break;
            case AttrValueKind::IntList: bytes += value.asIntList().size_bytes(); break;
            case AttrValueKind::DoubleList: bytes += value.asDoubleList().size_bytes(); break;
            case AttrValueKind::StringList: for (auto text : value.asStringList()) bytes += text.size(); break;
            }
        }
        for (std::size_t i = 0; i < ops.size(); ++i) {
            GraphPayload::RecordId id = prototypeId;
            if (i) {
                id = static_cast<GraphPayload::RecordId>(target.attrKeys_.size());
                target.attrKeys_.push_back(prototype.key);
                target.attrTags_.push_back(prototype.kind);
                target.attrPayloads_.push_back(prototype.payload);
            }
            target.setAttrRecord(ops[i].index - 1, key, id);
        }
        if (detail::graphProfileEnabled()) {
            profileCounters.attributeWrites.fetch_add(ops.size(), std::memory_order_relaxed);
            profileCounters.attributeBytes.fetch_add(bytes * ops.size(), std::memory_order_relaxed);
        }
    }

    ValueId Graph::findValue(SymbolId symbol) const noexcept
    {
        if (!symbol.valid()) return ValueId::invalid();
        const auto* binding = store_->symbolBinding(symbol);
        if (!binding || binding->kind != GraphStore::SymbolKind::kValue)
            return ValueId::invalid();
        return ValueId{binding->index, 0, graphId_};
    }


    OperationId Graph::findOperation(SymbolId symbol) const noexcept
    {
        if (!symbol.valid()) return OperationId::invalid();
        const auto* binding = store_->symbolBinding(symbol);
        if (!binding || binding->kind != GraphStore::SymbolKind::kOperation)
            return OperationId::invalid();
        return OperationId{binding->index, 0, graphId_};
    }


    ValueId Graph::findValue(std::string_view symbol) const
    {
        return findValue(lookupSymbol(symbol));
    }

    OperationId Graph::findOperation(std::string_view symbol) const
    {
        return findOperation(lookupSymbol(symbol));
    }

    OperationId Graph::referencedOperation(OperationId user, std::string_view key) const
    {
        const auto& payload = *store_;
        const auto row = payload.opIndex(user);
        if (!payload.operations_.alive_[row]) throw std::runtime_error("OperationId refers to erased operation");
        // Registered keys are stable across graphs. Older or unregistered
        // local keys still need the text comparison.
        static const auto reg = sharedAttributeKeys().lookup("regSymbol");
        static const auto latch = sharedAttributeKeys().lookup("latchSymbol");
        const auto shared = key == "regSymbol" ? reg : key == "latchSymbol" ? latch : 0;
        for (const auto record : payload.operations_.attrs_[row]) {
            const auto attr = payload.attrKeys_[record];
            if (shared && (attr & SharedAttributeKey) ? attr != (SharedAttributeKey | shared)
                                                      : payload.string(attr) != key) continue;
            if (payload.attrTags_[record] != AttrValueKind::String)
                throw std::invalid_argument("Wrong attribute type: " + std::string(key));
            // Payload strings and symbol reservations normally share an
            // intern pool. A string ID is not itself a symbol ID.
            const auto id = static_cast<uint32_t>(payload.attrPayloads_[record]);
            if (payload.stringPool_ != symbols_.stringPool_) return findOperation(payload.string(id));
            if (id >= symbols_.symbolsByStringId_.size()) return {};
            return findOperation(symbols_.symbolsByStringId_[id]);
        }
        return {};
    }

    SymbolId Graph::valueSymbol(ValueId id) const noexcept
    {
        if (id.graph != graphId_ || !id.index || id.index > store_->values_.size()) return SymbolId::invalid();
        const auto& values = store_->values_;
        const auto row = id.index - 1;
        return values.alive_[row] ? values.symbol_[row] : SymbolId::invalid();
    }


    SymbolId Graph::operationSymbol(OperationId id) const noexcept
    {
        if (id.graph != graphId_ || !id.index || id.index > store_->operations_.size()) return SymbolId::invalid();
        const auto& operations = store_->operations_;
        const auto row = id.index - 1;
        return operations.alive_[row] ? operations.symbol_[row] : SymbolId::invalid();
    }






    bool Graph::sameValueType(ValueId lhs, ValueId rhs) const
    {
        const auto a = store_->valueIndex(lhs);
        const auto b = store_->valueIndex(rhs);
        const auto& values = store_->values_;
        if (!values.alive_[a] || !values.alive_[b]) throw std::runtime_error("ValueId refers to erased value");
        // Both shapes are interned in this graph's topology pool.
        return values.width_[a] == values.width_[b] && values.isSigned_[a] == values.isSigned_[b] &&
               values.type_[a] == values.type_[b] && values.domain_[a] == values.domain_[b] &&
               values.shape_[a] == values.shape_[b];
    }





    std::optional<SrcLoc> Graph::valueSrcLoc(ValueId id) const
    {
        const auto row = store_->valueIndex(id);
        const auto& values = store_->values_;
        if (!values.alive_[row]) throw std::runtime_error("ValueId refers to erased value");
        return store_->srcLocValue(values.srcLoc_[row]);
    }





    AttrRange Graph::opAttrs(OperationId id) const { return opAttrRange(id); }

    AttrRange Graph::opAttrRange(OperationId id) const
    {
        const auto row = store_->opIndex(id);
        const auto& operations = store_->operations_;
        if (!operations.alive_[row]) throw std::runtime_error("OperationId refers to erased operation");
        return AttrRange(store_.get(), operations.attrs_[row]);
    }

    std::optional<SrcLoc> Graph::opSrcLoc(OperationId id) const
    {
        const auto row = store_->opIndex(id);
        const auto& operations = store_->operations_;
        if (!operations.alive_[row]) throw std::runtime_error("OperationId refers to erased operation");
        return store_->srcLocValue(operations.srcLoc_[row]);
    }


    Value Graph::getValue(ValueId id) const { return valueFromStore(id); }



    Operation Graph::getOperation(OperationId id) const { return operationFromStore(id); }


    void Graph::bindInputPort(std::string_view name, ValueId value)
    {
        GraphStore &builder = mutableStore();
        builder.bindInputPort(name, value);
    }

    void Graph::bindOutputPort(std::string_view name, ValueId value)
    {
        GraphStore &builder = mutableStore();
        builder.bindOutputPort(name, value);
    }

    void Graph::bindInoutPort(std::string_view name, ValueId in, ValueId out, ValueId oe)
    {
        GraphStore &builder = mutableStore();
        builder.bindInoutPort(name, in, out, oe);
    }

    void Graph::bindInputPorts(std::span<const Port> ports)
    {
        GraphStore &builder = mutableStore();
        builder.bindInputPorts(ports);
    }

    void Graph::bindOutputPorts(std::span<const Port> ports)
    {
        GraphStore &builder = mutableStore();
        builder.bindOutputPorts(ports);
    }

    void Graph::bindInoutPorts(std::span<const InoutPort> ports)
    {
        GraphStore &builder = mutableStore();
        builder.bindInoutPorts(ports);
    }

    bool Graph::removeInputPort(std::string_view name)
    {
        GraphStore &builder = mutableStore();
        bool removed = builder.removeInputPort(name);
        return removed;
    }

    bool Graph::removeOutputPort(std::string_view name)
    {
        GraphStore &builder = mutableStore();
        bool removed = builder.removeOutputPort(name);
        return removed;
    }

    bool Graph::removeInoutPort(std::string_view name)
    {
        GraphStore &builder = mutableStore();
        bool removed = builder.removeInoutPort(name);
        return removed;
    }

    ValueId Graph::inputPortValue(std::string_view name) const noexcept
    {
        return findPortValue(std::span<const Port>(store_->inputPorts_), name);
    }


    ValueId Graph::outputPortValue(std::string_view name) const noexcept
    {
        return findPortValue(std::span<const Port>(store_->outputPorts_), name);
    }


    void Graph::addOperand(OperationId op, ValueId value)
    {
        GraphStore &builder = mutableStore();
        builder.addOperand(op, value);
    }

    void Graph::addResult(OperationId op, ValueId value)
    {
        GraphStore &builder = mutableStore();
        builder.addResult(op, value);
    }

    void Graph::insertOperand(OperationId op, std::size_t index, ValueId value)
    {
        observeSemanticErase(op);
        GraphStore &builder = mutableStore();
        builder.insertOperand(op, index, value);
        indexSemanticBoundaryUses(BoundaryOperationIndex);
        if (const auto found = semanticBoundaryOperations_.find(op.index); found != semanticBoundaryOperations_.end())
            for (const auto position : found->second) {
                auto& use = semanticBoundaryUses_[position];
                if (use.source && use.user == op && use.operandIndex != std::numeric_limits<uint32_t>::max() &&
                    use.operandIndex >= index) ++use.operandIndex;
            }
    }

    void Graph::insertResult(OperationId op, std::size_t index, ValueId value)
    {
        GraphStore &builder = mutableStore();
        builder.insertResult(op, index, value);
    }

    void Graph::replaceOperand(OperationId op, std::size_t index, ValueId value)
    {
        observeSemanticErase(op);
        const auto operands = opOperands(op);
        if (index >= operands.size()) throw std::runtime_error("Operand index out of range");
        GraphStore &builder = mutableStore();
        builder.replaceOperand(op, index, value);
        indexSemanticBoundaryUses(BoundaryOperationIndex);
        if (const auto found = semanticBoundaryOperations_.find(op.index); found != semanticBoundaryOperations_.end())
            for (const auto position : found->second) {
                auto& use = semanticBoundaryUses_[position];
                if (!use.source || use.user != op || use.operandIndex != index || use.value == value) continue;
                if ((semanticBoundaryIndexMask_ & BoundaryValueIndex) && use.value)
                    eraseIndexedRow(semanticBoundaryValues_, semanticBoundaryValueSlots_, use.value.index, position);
                use.value = value;
                if ((semanticBoundaryIndexMask_ & BoundaryValueIndex) && use.value)
                    appendIndexedRow(semanticBoundaryValues_, semanticBoundaryValueSlots_, use.value.index, position);
            }
    }

    void Graph::replaceOperands(OperationId op, std::span<const ValueId> values)
    {
        slang::SmallVector<ValueId, 4> replacements;
        replacements.append(values.begin(), values.end());
        const auto oldCount = opOperands(op).size();
        observeSemanticErase(op);
        GraphStore& builder = mutableStore();
        builder.replaceOperands(op, std::span<const ValueId>{replacements.data(), replacements.size()});
        indexSemanticBoundaryUses(BoundaryOperationIndex);
        if (const auto found = semanticBoundaryOperations_.find(op.index); found != semanticBoundaryOperations_.end()) {
            const auto positions = found->second;
            for (const auto position : positions) {
                auto& use = semanticBoundaryUses_[position];
                if (!use.source || use.user != op || use.operandIndex == std::numeric_limits<uint32_t>::max()) continue;
                if (use.operandIndex < oldCount) eraseSemanticBoundaryUse(position);
                else use.operandIndex -= static_cast<uint32_t>(oldCount);
            }
        }
    }

    void Graph::guardShapeAlias(ValueId from, ValueId to, std::string_view api)
    {
        if (!from.valid() || !to.valid())
        {
            return;
        }
        if (!sameValueType(from, to))
        {
            throw std::runtime_error(std::string(api) +
                                     ": refusing to alias values with different types");
        }
    }

    void Graph::replaceResult(OperationId op, std::size_t index, ValueId value)
    {
        // 不在这里做 shape 校验：replaceResult 只改变 op 产出哪个 value，不改变
        // 任何 value 自身的类型（shape 创建即定型，不可变）。op 自身的结果类型
        // 契约由 grh.verify 事后强制。真正的别名通道是 replaceAllUses/eraseOp。
        const auto results = opResults(op);
        if (index >= results.size()) throw std::runtime_error("Result index out of range");
        const ValueId current = results[index];
        GraphStore &builder = mutableStore();
        builder.replaceResult(op, index, value);
        mergeValueSemanticIds(value, current);
        if (sameValueType(current, value)) redirectSemanticBindings(current, value);
    }

    void Graph::replaceImplementationResult(OperationId op, std::size_t index, ValueId value)
    {
        mutableStore().replaceResult(op, index, value);
    }

    void Graph::replaceAllUses(ValueId from, ValueId to)
    {
        guardShapeAlias(from, to, "replaceAllUses");
        if (detail::firrtlProvenanceEnabled() && from && to && from != to)
            detail::mergeFirrtlProvenance(*this, valueDef(to), valueDef(from));
        observeSemanticErase(from);
        GraphStore &builder = mutableStore();
        builder.replaceAllUses(from, to);
        mergeValueSemanticIds(to, from);
        redirectSemanticBindings(from, to);
    }

    bool Graph::eraseOperand(OperationId op, std::size_t index)
    {
        observeSemanticErase(op);
        GraphStore &builder = mutableStore();
        const bool erased = builder.eraseOperand(op, index);
        if (!erased) return false;
        indexSemanticBoundaryUses(BoundaryOperationIndex);
        if (const auto found = semanticBoundaryOperations_.find(op.index); found != semanticBoundaryOperations_.end()) {
            const auto positions = found->second;
            for (const auto position : positions) {
                auto& use = semanticBoundaryUses_[position];
                if (!use.source || use.user != op || use.operandIndex == std::numeric_limits<uint32_t>::max()) continue;
                if (use.operandIndex == index) eraseSemanticBoundaryUse(position);
                else if (use.operandIndex > index) --use.operandIndex;
            }
        }
        return true;
    }

    bool Graph::eraseResult(OperationId op, std::size_t index)
    {
        GraphStore &builder = mutableStore();
        return builder.eraseResult(op, index);
    }

    void Graph::observeSemanticErase(OperationId operation, std::span<const ValueId> replacements)
    {
        auto* exchangeObserver = semanticExchangeObserver_ &&
            !semanticExchangeObserver_->diagnosticOperationRemovalOnly() ? semanticExchangeObserver_ : nullptr;
        if ((!semanticNodeObserver_ && !exchangeObserver) || !store_->opAlive(operation)) return;
        const auto observe = [&](SemanticId id) {
            if (semanticNodeObserver_) semanticNodeObserver_->beforeNodeChange(id);
            if (exchangeObserver) exchangeObserver->touch(id, false);
        };
        // Observer refusal must precede physical deletion and use redirection.
        // Result/consumer owners can differ from the deleted operation's owners.
        // Only resultless members are public traversal roots. Resultful
        // membership remains private; its anchors, boundary references and
        // indexed fallback readers below notify the actual public consumers.
        const bool publicMemberRoot = exchangeObserver && opResults(operation).empty();
        if (semanticNodeObserver_ || publicMemberRoot)
            for (const auto id : opSemanticIds(operation)) {
                if (semanticNodeObserver_) semanticNodeObserver_->beforeNodeChange(id);
                if (publicMemberRoot) exchangeObserver->touch(id, false);
            }
        if (exchangeObserver) {
            indexSemanticBoundaryUses(BoundaryOperationIndex);
            if (const auto found = semanticBoundaryOperations_.find(operation.index); found != semanticBoundaryOperations_.end())
                for (const auto index : found->second) {
                    const auto& use = semanticBoundaryUses_[index];
                    if (use.source && use.target && use.user == operation) observe(use.target);
                }
        }
        for (const auto value : opResults(operation)) {
            if (exchangeObserver) exchangeObserver->valueDependenciesChanged(value);
            for (const auto id : valueSemanticIds(value)) observe(id);
            if (!replacements.empty()) {
                for (const auto& user : valueUsersSpan(value))
                    for (const auto id : opSemanticIds(user.operation)) observe(id);
            }
        }
        for (const auto value : replacements)
            for (const auto id : valueSemanticIds(value)) observe(id);
    }

    void Graph::observeSemanticErase(ValueId value)
    {
        auto* exchangeObserver = semanticExchangeObserver_ &&
            !semanticExchangeObserver_->diagnosticOperationRemovalOnly() ? semanticExchangeObserver_ : nullptr;
        if ((!semanticNodeObserver_ && !exchangeObserver) || !store_->valueAlive(value)) return;
        const auto observe = [&](SemanticId id) {
            if (semanticNodeObserver_) semanticNodeObserver_->beforeNodeChange(id);
            if (exchangeObserver) exchangeObserver->touch(id, false);
        };
        if (exchangeObserver) exchangeObserver->valueDependenciesChanged(value);
        for (const auto id : valueSemanticIds(value)) observe(id);
        for (const auto& user : valueUsersSpan(value))
            for (const auto id : opSemanticIds(user.operation)) observe(id);
    }

    bool Graph::eraseOp(OperationId op)
    {
        observeSemanticErase(op);
        GraphStore &builder = mutableStore();
        SymbolId declaredSymbol;
        if (builder.opAlive(op))
        {
            const std::size_t opIdx = builder.opIndex(op);
            declaredSymbol = builder.operations_[opIdx].symbol;
        }
        if (semanticExchangeObserver_ && builder.opAlive(op))
            semanticExchangeObserver_->operationRemovalPreparing(op, opSemanticIds(op));
        bool result = builder.eraseOp(op);
        if (result)
        {
            if (semanticExchangeObserver_)
                semanticExchangeObserver_->operationRemoved(op, opSemanticIds(op));
            setOpSemanticIds(op, {});
            eraseSemanticBindings(op);
            if (declaredSymbol.valid() && isDeclaredSymbol(declaredSymbol))
            {
                removeDeclaredSymbol(declaredSymbol);
            }
            removeSymbolFromGenerateGroups(declaredSymbol);

        }
        return result;
    }

    bool Graph::eraseOp(OperationId op, std::span<const ValueId> replacementResults)
    {
        // The builder path aliases each old result to its replacement without
        // shape checks; keep the type-honesty invariant on this shortcut too.
        const auto results = opResults(op);
        const std::size_t n = std::min(results.size(), replacementResults.size());
        for (std::size_t i = 0; i < n; ++i)
        {
            guardShapeAlias(results[i], replacementResults[i], "eraseOp");
        }
        if (detail::firrtlProvenanceEnabled())
            for (std::size_t i = 0; i < n; ++i)
                detail::mergeFirrtlProvenance(*this, valueDef(replacementResults[i]), op);
        observeSemanticErase(op, replacementResults);
        GraphStore &builder = mutableStore();
        SymbolId declaredSymbol;
        if (builder.opAlive(op))
        {
            const std::size_t opIdx = builder.opIndex(op);
            declaredSymbol = builder.operations_[opIdx].symbol;
            if (semanticExchangeObserver_)
                semanticExchangeObserver_->operationRemovalPreparing(op, opSemanticIds(op));
        }
        bool result = builder.eraseOp(op, replacementResults);
        if (result)
        {
            if (semanticExchangeObserver_)
                semanticExchangeObserver_->operationRemoved(op, opSemanticIds(op));
            setOpSemanticIds(op, {});
            for (std::size_t i = 0; i < results.size(); ++i) {
                mergeValueSemanticIds(replacementResults[i], results[i]);
                redirectSemanticBindings(results[i], replacementResults[i]);
            }
            eraseSemanticBindings(op);
            if (declaredSymbol.valid() && isDeclaredSymbol(declaredSymbol))
            {
                removeDeclaredSymbol(declaredSymbol);
            }
            removeSymbolFromGenerateGroups(declaredSymbol);

        }
        return result;
    }

    bool Graph::eraseOpUnchecked(OperationId op)
    {
        return eraseOpUncheckedImpl(op, nullptr);
    }

    bool Graph::eraseOpDeferringSemanticRemoval(OperationId op, std::vector<OperationId>& pending)
    {
        return eraseOpUncheckedImpl(op, !semanticNodeObserver_ && !semanticExchangeObserver_ ? &pending : nullptr);
    }

    bool Graph::eraseOpUncheckedImpl(OperationId op, std::vector<OperationId>* pending)
    {
        observeSemanticErase(op);
        GraphStore &builder = mutableStore();
        SymbolId declaredSymbol;
        bool deferred = false;
        if (builder.opAlive(op))
        {
            const std::size_t opIdx = builder.opIndex(op);
            declaredSymbol = builder.operations_.symbol_[opIdx];
            if (semanticExchangeObserver_)
                semanticExchangeObserver_->operationRemovalPreparing(op, opSemanticIds(op));
            if (pending && !opSemanticIds(op).empty()) {
                pending->push_back(op);
                deferred = true;
            }
        }
        bool result = builder.eraseOpUnchecked(op);
        if (result)
        {
            if (semanticExchangeObserver_)
                semanticExchangeObserver_->operationRemoved(op, opSemanticIds(op));
            if (!deferred) setOpSemanticIds(op, {});
            eraseSemanticBindings(op);
            if (declaredSymbol.valid() && isDeclaredSymbol(declaredSymbol))
            {
                removeDeclaredSymbol(declaredSymbol);
            }
            removeSymbolFromGenerateGroups(declaredSymbol);

        }
        return result;
    }

    void Graph::finishErasedOpSemanticRemoval(std::span<const OperationId> pending)
    {
        if (pending.empty()) return;
        auto& tree = *semanticTree_;
        auto& operations = store_->operations_;
        slang::flat_hash_map<SemanticId, std::size_t> largeNodes;
        for (const auto operation : pending) {
            for (const auto id : opSemanticIds(operation)) {
                const auto count = tree.operations(id).size();
                if (count >= 64) ++largeNodes[id];
                else tree.removeOperation(id, {operation.index, operation.generation});
            }
        }
        for (auto& [id, count] : largeNodes) {
            if (count >= 8 && count >= tree.operations(id).size() / 8) {
                tree.pruneErasedOperations(id, operations.alive_, count);
                count = 0;
            }
        }
        for (const auto operation : pending) {
            for (const auto id : opSemanticIds(operation)) {
                if (const auto entry = largeNodes.find(id); entry != largeNodes.end() && entry->second)
                    tree.removeOperation(id, {operation.index, operation.generation});
            }
            operations.semantics_[store_->opIndex(operation)] = {};
        }
    }

    bool Graph::eraseValue(ValueId value)
    {
        observeSemanticErase(value);
        GraphStore &builder = mutableStore();
        SymbolId declaredSymbol;
        if (builder.valueAlive(value))
        {
            const std::size_t valIdx = builder.valueIndex(value);
            declaredSymbol = builder.values_.symbol_[valIdx];
        }
        bool result = builder.eraseValue(value);
        if (result)
        {
            setValueSemanticIds(value, {});
            eraseSemanticBindings(value);
            if (declaredSymbol.valid() && isDeclaredSymbol(declaredSymbol))
            {
                removeDeclaredSymbol(declaredSymbol);
            }
            removeSymbolFromGenerateGroups(declaredSymbol);

        }
        return result;
    }

    bool Graph::eraseValueUnchecked(ValueId value)
    {
        observeSemanticErase(value);
        GraphStore &builder = mutableStore();
        SymbolId declaredSymbol;
        if (builder.valueAlive(value))
        {
            const std::size_t valIdx = builder.valueIndex(value);
            declaredSymbol = builder.values_.symbol_[valIdx];
        }
        bool result = builder.eraseValueUnchecked(value);
        if (result)
        {
            setValueSemanticIds(value, {});
            eraseSemanticBindings(value);
            if (declaredSymbol.valid() && isDeclaredSymbol(declaredSymbol))
            {
                removeDeclaredSymbol(declaredSymbol);
            }
            removeSymbolFromGenerateGroups(declaredSymbol);

        }
        return result;
    }

    void Graph::setAttr(OperationId op, std::string_view key, AttributeValue value)
    {
        GraphStore &builder = mutableStore();
        builder.setAttr(op, key, std::move(value));
    }

    void Graph::setAttrView(OperationId op, std::string_view key, AttrValueView value)
    {
        mutableStore().setAttrView(op, key, value);
    }

    void Graph::setSingletonStringListAttr(OperationId op, std::string_view key, std::string_view value)
    {
        mutableStore().setSingletonStringListAttr(op, key, value);
    }

    void Graph::setSingletonIntListAttr(OperationId op, std::string_view key, int64_t value)
    {
        mutableStore().setSingletonIntListAttr(op, key, value);
    }

    void Graph::setOpKind(OperationId op, OperationKind kind)
    {
        GraphStore &builder = mutableStore();
        builder.setOpKind(op, kind);
    }

    bool Graph::eraseAttr(OperationId op, std::string_view key)
    {
        GraphStore &builder = mutableStore();
        return builder.eraseAttr(op, key);
    }

    void Graph::setValueSrcLoc(ValueId value, SrcLoc loc)
    {
        GraphStore &builder = mutableStore(false);
        builder.setValueSrcLoc(value, std::move(loc));
    }

    void Graph::setValueSrcLocView(ValueId value, SrcLocView loc)
    {
        mutableStore(false).setValueSrcLocView(value, loc);
    }

    GraphPayload::RecordId Graph::importSrcLoc(const Graph& source, GraphPayload::RecordId id,
                                              SrcLocImportContext& context)
    {
        if (!id) return 0;
        prepareSrcLocImport(source, context);
        return importPreparedSrcLoc(source, id, context);
    }

    void Graph::prepareSrcLocImport(const Graph& source, SrcLocImportContext& context)
    {
        const bool sourceChanged = context.source_.owner_before(source.store_) ||
            source.store_.owner_before(context.source_) || context.sourceEpoch_ != source.srcLocEpoch_;
        const bool targetChanged = context.target_.owner_before(store_) ||
            store_.owner_before(context.target_) || context.targetEpoch_ != srcLocEpoch_;
        if (sourceChanged || targetChanged) {
            context.records_.clear();
            context.strings_.clear();
            context.blockStrings_.reset();
            context.source_ = source.store_;
            context.target_ = store_;
            context.sourceEpoch_ = source.srcLocEpoch_;
            context.targetEpoch_ = srcLocEpoch_;
        }
        context.records_.resize(source.store_->srcLocs_.size());
    }

    GraphPayload::RecordId Graph::importPreparedSrcLoc(const Graph& source, GraphPayload::RecordId id,
                                                      SrcLocImportContext& context)
    {
        if (!id) return 0;
        if (id >= context.records_.size()) throw std::out_of_range("GraphStore SrcLoc id");
        auto& mapped = context.records_[id];
        if (mapped) return mapped;
        const auto importString = [&](GraphPayload::StringId sourceId) {
            if (!sourceId) return GraphPayload::StringId{0};
            if (context.blockStrings_ && sourceId < context.blockStrings_->size()) {
                auto& targetId = (*context.blockStrings_)[sourceId];
                if (!targetId) targetId = store_->internString(source.store_->string(sourceId));
                return targetId;
            }
            if (const auto found = context.strings_.find(sourceId); found != context.strings_.end())
                return found->second;
            const auto targetId = store_->internString(source.store_->string(sourceId));
            context.strings_.emplace(sourceId, targetId);
            return targetId;
        };
        auto record = source.store_->srcLoc(id);
        record.file = importString(record.file);
        record.origin = importString(record.origin);
        record.pass = importString(record.pass);
        record.note = importString(record.note);
        mapped = store_->internSrcLocRecord(record);
        return mapped;
    }

    void Graph::copyValueSrcLoc(ValueId value, const Graph& source, ValueId sourceValue)
    {
        copyValueSrcLoc(value, source, sourceValue, nullptr);
    }

    void Graph::copyValueSrcLoc(ValueId value, const Graph& source, ValueId sourceValue,
                               SrcLocImportContext& context)
    {
        copyValueSrcLoc(value, source, sourceValue, &context);
    }

    void Graph::copyValueSrcLoc(ValueId value, const Graph& source, ValueId sourceValue,
                               SrcLocImportContext* context)
    {
        const auto sourceData = source.store_->values_.at(source.store_->valueIndex(sourceValue));
        if (!sourceData.alive) throw std::runtime_error("ValueId refers to erased value");
        GraphStore& target = mutableStore(false);
        const std::size_t index = target.valueIndex(value);
        if (!target.values_[index].alive) throw std::runtime_error("ValueId refers to erased value");
        const GraphPayload::RecordId sourceId = sourceData.srcLoc;
        const GraphPayload::RecordId targetId = this == &source
            ? sourceId : context ? importSrcLoc(source, sourceId, *context)
                                 : target.importSrcLoc(*source.store_, sourceId);
        target.values_[index].srcLoc = targetId;
        if (sourceId && detail::graphProfileEnabled()) {
            const auto& record = source.store_->srcLoc(sourceId);
            const uint64_t bytes = source.store_->string(record.file).size() +
                source.store_->string(record.origin).size() + source.store_->string(record.pass).size() +
                source.store_->string(record.note).size();
            profileCounters.srcLocWrites.fetch_add(1, std::memory_order_relaxed);
            profileCounters.srcLocBytes.fetch_add(bytes, std::memory_order_relaxed);
        }
    }

    void Graph::setValueShape(ValueId value, std::span<const int64_t> shape)
    {
        GraphStore &builder = mutableStore();
        builder.setValueShape(value, shape);
    }

    void Graph::setOpSrcLoc(OperationId op, SrcLoc loc)
    {
        GraphStore &builder = mutableStore(false);
        builder.setOpSrcLoc(op, std::move(loc));
    }

    void Graph::setOpSrcLocView(OperationId op, SrcLocView loc)
    {
        mutableStore(false).setOpSrcLocView(op, loc);
    }

    void Graph::setOpAndValueSrcLocView(OperationId op, ValueId value, SrcLocView loc)
    {
        mutableStore(false).setOpAndValueSrcLocView(op, value, loc);
    }

    void Graph::copyOpSrcLoc(OperationId op, const Graph& source, OperationId sourceOp)
    {
        copyOpSrcLoc(op, source, sourceOp, nullptr);
    }

    void Graph::copyOpSrcLoc(OperationId op, const Graph& source, OperationId sourceOp,
                            SrcLocImportContext& context)
    {
        copyOpSrcLoc(op, source, sourceOp, &context);
    }

    void Graph::copyOpSrcLoc(OperationId op, const Graph& source, OperationId sourceOp,
                            SrcLocImportContext* context)
    {
        const auto sourceData = source.store_->operations_.at(source.store_->opIndex(sourceOp));
        if (!sourceData.alive) throw std::runtime_error("OperationId refers to erased operation");
        GraphStore& target = mutableStore(false);
        const std::size_t index = target.opIndex(op);
        if (!target.operations_[index].alive) throw std::runtime_error("OperationId refers to erased operation");
        const GraphPayload::RecordId sourceId = sourceData.srcLoc;
        const GraphPayload::RecordId targetId = this == &source
            ? sourceId : context ? importSrcLoc(source, sourceId, *context)
                                 : target.importSrcLoc(*source.store_, sourceId);
        target.operations_[index].srcLoc = targetId;
        detail::copyFirrtlProvenance(*this, op, source, sourceOp);
        if (sourceId && detail::graphProfileEnabled()) {
            const auto& record = source.store_->srcLoc(sourceId);
            const uint64_t bytes = source.store_->string(record.file).size() +
                source.store_->string(record.origin).size() + source.store_->string(record.pass).size() +
                source.store_->string(record.note).size();
            profileCounters.srcLocWrites.fetch_add(1, std::memory_order_relaxed);
            profileCounters.srcLocBytes.fetch_add(bytes, std::memory_order_relaxed);
        }
    }

    void Graph::setOpSymbol(OperationId op, SymbolId sym)
    {
        // Only rebinds the op's symbol. declaredSymbols_/generateGroups_
        // membership is keyed on SymbolId and is intentionally not updated:
        // symbol transplantation (handing the old SymbolId to an equivalent
        // new entity) preserves membership naturally, while a plain rename
        // leaves the old SymbolId's membership untouched.
        GraphStore &builder = mutableStore();
        builder.setOpSymbol(op, sym);
    }

    void Graph::setValueSymbol(ValueId value, SymbolId sym)
    {
        // Only rebinds the value's symbol; same declaredSymbols_/generateGroups_
        // membership contract as setOpSymbol.
        GraphStore &builder = mutableStore();
        builder.setValueSymbol(value, sym);
    }

    void Graph::clearOpSymbol(OperationId op)
    {
        GraphStore &builder = mutableStore();
        builder.clearOpSymbol(op);
    }

    void Graph::clearValueSymbol(ValueId value)
    {
        GraphStore &builder = mutableStore();
        builder.clearValueSymbol(value);
    }

    void Graph::writeJson(slang::JsonWriter &writer, bool emitDefUsers, bool emitSourceLocations) const
    {
        auto requireSymbolText = [&](SymbolId sym, std::string_view context) -> std::string_view
        {
            if (!sym.valid())
            {
                throw std::runtime_error(std::string(context) + " symbol is invalid");
            }
            if (!symbols_.valid(sym))
            {
                throw std::runtime_error(std::string(context) + " symbol is not in the symbol table");
            }
            std::string_view text = symbols_.text(sym);
            if (text.empty())
            {
                throw std::runtime_error(std::string(context) + " symbol is empty");
            }
            return text;
        };
        auto requirePortName = [&](std::string_view name, std::string_view context) -> std::string_view
        {
            if (name.empty())
            {
                throw std::runtime_error(std::string(context) + " name is empty");
            }
            return name;
        };

        uint32_t maxValueIndex = 0;
        for (const auto valueId : values()) maxValueIndex = std::max(maxValueIndex, valueId.index);
        uint32_t maxOperationIndex = 0;
        for (const auto opId : operations()) maxOperationIndex = std::max(maxOperationIndex, opId.index);
        std::vector<uint32_t> valueLocalIds(static_cast<std::size_t>(maxValueIndex) + 1, 0);
        std::vector<uint32_t> operationLocalIds(static_cast<std::size_t>(maxOperationIndex) + 1, 0);
        uint32_t nextValueId = 1;
        for (const auto valueId : values())
            valueLocalIds[valueId.index] = nextValueId++;
        uint32_t nextOperationId = 1;
        for (const auto opId : operations())
            operationLocalIds[opId.index] = nextOperationId++;
        const auto valueLocalId = [&](ValueId value) -> uint32_t {
            if (value.index >= valueLocalIds.size() || valueLocalIds[value.index] == 0)
                throw std::runtime_error("JSON value reference is not a live graph value");
            return valueLocalIds[value.index];
        };
        const auto operationLocalId = [&](OperationId op) -> uint32_t {
            if (op.index >= operationLocalIds.size() || operationLocalIds[op.index] == 0)
                throw std::runtime_error("JSON operation reference is not a live graph operation");
            return operationLocalIds[op.index];
        };

        writer.startObject();
        writer.writeProperty("symbol");
        if (symbol_.empty())
        {
            throw std::runtime_error("Graph symbol is empty");
        }
        writer.writeValue(symbol_);

        if (semanticTree_)
        {
            const auto& tree = *semanticTree_;
            writer.writeProperty("semanticTree");
            writer.startObject();
            writer.writeProperty("sourceUnit");
            writer.writeValue(tree.sourceUnit());
            writer.writeProperty("circuit");
            writer.writeValue(tree.circuit());
            writer.writeProperty("rootPath");
            writer.writeValue(static_cast<int64_t>(tree.root()));
            writer.writeProperty("namesFlattened");
            writer.writeValue(tree.namesFlattened());
            writer.writeProperty("nextNodeId");
            writer.writeValue(static_cast<int64_t>(tree.nextNodeId()));
            writer.writeProperty("paths");
            writer.startArray();
            for (const auto id : tree.pathIds()) {
                writer.startObject();
                writer.writeProperty("id");
                writer.writeValue(static_cast<int64_t>(id));
                writer.writeProperty("parent");
                writer.writeValue(static_cast<int64_t>(tree.pathEntry(id).parent));
                writer.writeProperty("name");
                writer.writeValue(tree.pathName(id));
                writer.endObject();
            }
            writer.endArray();
            writer.writeProperty("nodes");
            writer.startArray();
            for (const auto id : tree.nodeIds()) {
                writer.startObject();
                writer.writeProperty("id");
                writer.writeValue(static_cast<int64_t>(id));
                writer.writeProperty("parent");
                writer.writeValue(static_cast<int64_t>(tree.node(id).parent));
                writer.writeProperty("name");
                writer.writeValue(tree.name(id));
                std::vector<uint32_t> refs;
                refs.reserve(tree.operations(id).size());
                for (const auto ref : tree.operations(id))
                    refs.push_back(operationLocalId(OperationId{ref.index, ref.generation, graphId_}));
                std::sort(refs.begin(), refs.end());
                writer.writeProperty("ops");
                writer.startArray();
                for (const auto ref : refs) writer.writeValue(static_cast<int64_t>(ref));
                writer.endArray();
                refs.clear();
                refs.reserve(tree.anchors(id).size());
                for (const auto ref : tree.anchors(id))
                    refs.push_back(valueLocalId(ValueId{ref.index, ref.generation, graphId_}));
                std::sort(refs.begin(), refs.end());
                writer.writeProperty("anchors");
                writer.startArray();
                for (const auto ref : refs) writer.writeValue(static_cast<int64_t>(ref));
                writer.endArray();
                writer.endObject();
            }
            writer.endArray();
            writer.writeProperty("boundaryUses");
            writer.startArray();
            for (const auto &use : semanticBoundaryUses_) {
                if (!use.source || !use.target) continue;
                writer.startObject();
                writer.writeProperty("source"); writer.writeValue(static_cast<int64_t>(use.source));
                writer.writeProperty("target"); writer.writeValue(static_cast<int64_t>(use.target));
                writer.writeProperty("value"); writer.writeValue(static_cast<int64_t>(use.value ? valueLocalId(use.value) : 0));
                writer.writeProperty("user"); writer.writeValue(static_cast<int64_t>(use.user ? operationLocalId(use.user) : 0));
                writer.writeProperty("operandIndex"); writer.writeValue(static_cast<int64_t>(use.operandIndex));
                writer.writeProperty("kind"); writer.writeValue(use.kind);
                writer.endObject();
            }
            writer.endArray();
            writer.endObject();
        }
        writer.writeProperty("metadata");
        writer.startObject();
        for (const auto segment : metadataSegments()) {
            for (const AttrKV& entry : segment) {
                writer.writeProperty(entry.key);
                writer.startObject();
                writeAttributeValue(writer, entry.value);
                writer.endObject();
            }
        }
        writer.endObject();

        writer.writeProperty("declaredSymbols");
        writer.startArray();
        for (const auto sym : declaredSymbols_)
        {
            writer.writeValue(requireSymbolText(sym, "Declared symbol"));
        }
        writer.endArray();

        if (!generateGroups_.empty())
        {
            writer.writeProperty("generateGroups");
            writer.startArray();
            for (const GenerateGroup &group : generateGroups_)
            {
                writer.startObject();
                writer.writeProperty("scope");
                writer.writeValue(requireSymbolText(group.scope, "Generate group scope"));
                writer.writeProperty("name");
                writer.writeValue(requireSymbolText(group.name, "Generate group name"));
                writer.writeProperty("symbols");
                writer.startArray();
                for (const auto sym : group.symbols)
                {
                    writer.writeValue(requireSymbolText(sym, "Generate group symbol"));
                }
                writer.endArray();
                writer.endObject();
            }
            writer.endArray();
        }

        writer.writeProperty("vals");
        writer.startArray();
        for (const auto &valueId : values())
        {
            const Value value = getValue(valueId);
            writer.startObject();
            writer.writeProperty("id");
            writer.writeValue(static_cast<int64_t>(valueLocalId(value.id())));
            if (value.symbol().valid())
            {
                writer.writeProperty("sym");
                writer.writeValue(requireSymbolText(value.symbol(), "Value"));
            }
            writer.writeProperty("w");
            writer.writeValue(static_cast<int64_t>(value.width()));
            writer.writeProperty("sgn");
            writer.writeValue(value.isSigned());
            writer.writeProperty("type");
            writer.writeValue(std::string(toString(value.type())));
            writer.writeProperty("domain");
            writer.writeValue(toString(value.domain()));
            writer.writeProperty("in");
            writer.writeValue(value.isInput());
            writer.writeProperty("out");
            writer.writeValue(value.isOutput());
            writer.writeProperty("inout");
            writer.writeValue(value.isInout());
            if (!value.shape().empty())
            {
                writer.writeProperty("shape");
                writer.startArray();
                for (const int64_t dim : value.shape())
                {
                    writer.writeValue(dim);
                }
                writer.endArray();
            }
            if (emitDefUsers && value.definingOp().valid())
            {
                Operation defOp = getOperation(value.definingOp());
                writer.writeProperty("def");
                writer.writeValue(static_cast<int64_t>(operationLocalId(defOp.id())));
            }

            if (emitDefUsers)
            {
                writer.writeProperty("users");
                writer.startArray();
                std::vector<ValueUser> orderedUsers(value.users().begin(), value.users().end());
                std::sort(orderedUsers.begin(), orderedUsers.end(), [&](const ValueUser &left, const ValueUser &right) {
                    if (operationLocalId(left.operation) != operationLocalId(right.operation))
                        return operationLocalId(left.operation) < operationLocalId(right.operation);
                    return left.operandIndex < right.operandIndex;
                });
                for (const auto &user : orderedUsers)
                {
                    writer.startObject();
                    writer.writeProperty("op");
                    writer.writeValue(static_cast<int64_t>(operationLocalId(user.operation)));
                    writer.writeProperty("idx");
                    writer.writeValue(static_cast<int64_t>(user.operandIndex));
                    writer.endObject();
                }
                writer.endArray();
            }
            if (emitSourceLocations) writeSrcLoc(writer, value.srcLoc());
            writer.endObject();
        }
        writer.endArray();

        writer.writeProperty("ports");
        writer.startObject();

        writer.writeProperty("in");
        writer.startArray();
        for (const auto &port : inputPorts())
        {
            writer.startObject();
            writer.writeProperty("name");
            writer.writeValue(requirePortName(port.name, "Input port"));
            writer.writeProperty("val");
            writer.writeValue(static_cast<int64_t>(valueLocalId(port.value)));
            writer.endObject();
        }
        writer.endArray();

        writer.writeProperty("out");
        writer.startArray();
        for (const auto &port : outputPorts())
        {
            writer.startObject();
            writer.writeProperty("name");
            writer.writeValue(requirePortName(port.name, "Output port"));
            writer.writeProperty("val");
            writer.writeValue(static_cast<int64_t>(valueLocalId(port.value)));
            writer.endObject();
        }
        writer.endArray();

        writer.writeProperty("inout");
        writer.startArray();
        for (const auto &port : inoutPorts())
        {
            writer.startObject();
            writer.writeProperty("name");
            writer.writeValue(requirePortName(port.name, "Inout port"));
            writer.writeProperty("in");
            writer.writeValue(static_cast<int64_t>(valueLocalId(port.in)));
            writer.writeProperty("out");
            writer.writeValue(static_cast<int64_t>(valueLocalId(port.out)));
            writer.writeProperty("oe");
            writer.writeValue(static_cast<int64_t>(valueLocalId(port.oe)));
            writer.endObject();
        }
        writer.endArray();

        writer.endObject(); // ports

        writer.writeProperty("ops");
        writer.startArray();
        for (const auto &opId : operations())
        {
            const Operation op = getOperation(opId);
            writer.startObject();
            writer.writeProperty("id");
            writer.writeValue(static_cast<int64_t>(operationLocalId(op.id())));
            if (op.symbol().valid())
            {
                writer.writeProperty("sym");
                writer.writeValue(requireSymbolText(op.symbol(), "Operation"));
            }
            const auto* definition = findOpDefinition(op.kind());
            if (!definition)
                throw std::runtime_error("Cannot store an unknown operation kind");
            writer.writeProperty("kind");
            writer.writeValue(definition->name);

            writer.writeProperty("in");
            writer.startArray();
            for (const auto &operand : op.operands())
            {
                writer.writeValue(static_cast<int64_t>(valueLocalId(operand)));
            }
            writer.endArray();

            writer.writeProperty("out");
            writer.startArray();
            for (const auto &result : op.results())
            {
                writer.writeValue(static_cast<int64_t>(valueLocalId(result)));
            }
            writer.endArray();


            if (!op.attrs().empty())
            {
                writer.writeProperty("attrs");
                writer.startObject();
                for (const auto &attr : op.attrs())
                {
                    writer.writeProperty(attr.key);
                    writer.startObject();
                    writeAttributeValue(writer, attr.value);
                    writer.endObject();
                }
                writer.endObject();
            }

            if (emitSourceLocations) writeSrcLoc(writer, op.srcLoc());
            writer.endObject();
        }
        writer.endArray();

        writer.endObject();
    }

    GraphStore& Graph::mutableStore(bool affectsLocalCycles)
    {
        const bool preserveProof = !affectsLocalCycles && localCyclesChecked();
        owner_->touch();
        compacted_ = false;
        ++mutationEpoch_;
        if (preserveProof) localCycleProof_ = mutationEpoch_;
        return *store_;
    }


    void Graph::reserveSymbolCapacity(std::size_t count)
    {
        symbols_.reserve(count);
        store_->reserveSymbols(count);
    }

    void Graph::reserveDeclaredSymbolCapacity(std::size_t count)
    {
        declaredSymbols_.reserve(count);
        declaredSymbolSlots_.reserve(count);
    }

    void Graph::reserveValueCapacity(std::size_t count)
    {
        GraphStore &builder = mutableStore();
        builder.reserveValues(count);
    }

    void Graph::reserveSrcLocCapacity(std::size_t count)
    {
        store_->reserveSrcLocRecords(count);
    }

    void GraphPayload::reserveSrcLocRecords(std::size_t count)
    {
        srcLocs_.reserve(count + 1);
        // Slots never move once active. A failed probe therefore stays full,
        // and all records in the overflow map remain reachable after appends.
        if (!srcLocSlots_.empty()) return;
        if (count < 4096) {
            srcLocIds_.reserve(count);
            return;
        }
        srcLocSlots_.resize(std::bit_ceil(count + count / 2));
        for (std::size_t i = 1; i < srcLocs_.size(); ++i)
            if (auto* slot = findSrcLocSlot(srcLocs_[i]))
                *slot = static_cast<GraphPayload::RecordId>(i);
    }

    void Graph::reserveOperationCapacity(std::size_t count)
    {
        GraphStore &builder = mutableStore();
        builder.reserveOperations(count);
    }

    void Graph::reserveOpOperandCapacity(OperationId op, std::size_t count)
    {
        mutableStore().reserveOpOperands(op, count);
    }

    void Graph::reserveOpResultCapacity(OperationId op, std::size_t count)
    {
        mutableStore().reserveOpResults(op, count);
    }

    void Graph::reserveOpAttrCapacity(OperationId op, std::size_t count)
    {
        mutableStore().reserveOpAttrs(op, count);
    }

    Value Graph::valueFromStore(ValueId id) const
    {
        id.assertGraph(graphId_);
        if (id.index == 0 || id.index > store_->values_.size())
        {
            throw std::runtime_error("ValueId out of range");
        }
        const std::size_t idx = static_cast<std::size_t>(id.index - 1);
        const auto data = store_->values_[idx];
        if (!data.alive)
        {
            throw std::runtime_error("ValueId refers to erased value");
        }

        std::string symbolText = symbolTextOrEmpty(symbols_, data.symbol);
        return Value(id,
                     data.symbol,
                     std::move(symbolText),
                     data.width,
                     data.isSigned,
                     data.type,
                     data.domain,
                     data.shape,
                     data.isInput,
                     data.isOutput,
                     data.isInout,
                     data.definingOp,
                     std::span<const ValueUser>(),
                     store_->srcLocValue(data.srcLoc),
                     this,
                     false);
    }

    Operation Graph::operationFromStore(OperationId id) const
    {
        id.assertGraph(graphId_);
        if (id.index == 0 || id.index > store_->operations_.size())
        {
            throw std::runtime_error("OperationId out of range");
        }
        const std::size_t idx = static_cast<std::size_t>(id.index - 1);
        const auto data = store_->operations_[idx];
        if (!data.alive)
        {
            throw std::runtime_error("OperationId refers to erased operation");
        }

        std::string symbolText = symbolTextOrEmpty(symbols_, data.symbol);
        return Operation(id,
                         data.kind,
                         data.symbol,
                         std::move(symbolText),
                         data.operands,
                         data.results,
                         [&] {
                             std::vector<AttrKV> attrs;
                             attrs.reserve(data.attrs.size());
                             for (const auto attr : opAttrRange(id))
                                 attrs.push_back({std::string(attr.key()), attr.value().toOwned()});
                             return attrs;
                         }(),
                         store_->srcLocValue(data.srcLoc));
    }

    std::span<const ValueUser> Graph::valueUsersSpan(ValueId id) const noexcept
    {
        if (id.graph != graphId_ || !id.index || id.index > store_->valueUsers_.size()) return {};
        if (!store_->values_.alive_[id.index - 1]) return {};
        return store_->valueUsers_[id.index - 1];
    }


    Graph &Design::addGraphInternal(std::unique_ptr<Graph> graph)
    {
        touch();
        auto sym = graph->symbol();
        auto [it, inserted] = graphs_.emplace(sym, std::move(graph));
        if (!inserted)
        {
            throw std::runtime_error("Duplicated graph symbol: " + sym);
        }
        graphOrder_.push_back(sym);
        return *it->second;
    }

    Graph &Design::createGraph(std::string symbol)
    {
        return publishGraph(createUnpublishedGraph(std::move(symbol)));
    }

    std::unique_ptr<Graph> Design::createUnpublishedGraph(std::string symbol)
    {
        touch();
        if (symbol.empty())
        {
            throw std::invalid_argument("Graph symbol must not be empty");
        }
        if (graphs_.contains(symbol))
        {
            throw std::runtime_error("Duplicated graph symbol: " + symbol);
        }
        SymbolId graphSymbol = designSymbols_.contains(symbol) ? designSymbols_.lookup(symbol) : designSymbols_.intern(symbol);
        GraphId graphId = designSymbols_.allocateGraphId(graphSymbol);
        return std::make_unique<Graph>(*this, std::move(symbol), graphId);
    }

    Graph& Design::publishGraph(std::unique_ptr<Graph> graph) {
        if (!graph) throw std::invalid_argument("Cannot publish a null graph");
        if (&graph->owner() != this)
            throw std::invalid_argument("Cannot publish a graph owned by another design");
        const auto symbol = designSymbols_.lookup(graph->symbol());
        if (!symbol.valid() || designSymbols_.lookupGraphId(symbol) != graph->id())
            throw std::invalid_argument("Cannot publish a graph without its reserved GraphId");
        if (graphs_.contains(graph->symbol()))
            throw std::runtime_error("Duplicated graph symbol: " + graph->symbol());
        return addGraphInternal(std::move(graph));
    }

    bool Design::deleteGraph(std::string_view name)
    {
        touch();
        std::string key(name);
        std::string symbol;
        if (auto it = graphs_.find(key); it != graphs_.end())
        {
            symbol = key;
        }
        else if (auto aliasIt = graphAliasBySymbol_.find(key); aliasIt != graphAliasBySymbol_.end())
        {
            symbol = aliasIt->second;
        }
        else
        {
            return false;
        }

        SymbolId declaredSymbol = designSymbols_.lookup(symbol);
        if (declaredSymbol.valid())
        {
            removeDeclaredSymbol(declaredSymbol);
            designSymbols_.releaseGraphId(declaredSymbol);
        }

        graphs_.erase(symbol);
        auto orderIt = std::remove(graphOrder_.begin(), graphOrder_.end(), symbol);
        if (orderIt != graphOrder_.end())
        {
            graphOrder_.erase(orderIt, graphOrder_.end());
        }

        auto topIt = std::remove(topGraphs_.begin(), topGraphs_.end(), symbol);
        if (topIt != topGraphs_.end())
        {
            topGraphs_.erase(topIt, topGraphs_.end());
        }

        for (auto it = graphAliasBySymbol_.begin(); it != graphAliasBySymbol_.end();)
        {
            if (it->second == symbol)
            {
                it = graphAliasBySymbol_.erase(it);
            }
            else
            {
                ++it;
            }
        }
        return true;
    }

    Graph &Design::cloneGraph(std::string_view sourceName, std::string newName)
    {
        Graph *source = findGraph(sourceName);
        if (!source)
        {
            throw std::runtime_error("Source graph not found: " + std::string(sourceName));
        }
        if (newName.empty())
        {
            throw std::invalid_argument("Graph symbol must not be empty");
        }
        if (graphs_.contains(newName))
        {
            throw std::runtime_error("Duplicated graph symbol: " + newName);
        }

        SymbolId graphSymbol = designSymbols_.contains(newName)
                                   ? designSymbols_.lookup(newName)
                                   : designSymbols_.intern(newName);
        GraphId graphId = designSymbols_.allocateGraphId(graphSymbol);
        auto instance = std::make_unique<Graph>(*this, std::move(newName), graphId);
        Graph &clone = addGraphInternal(std::move(instance));
        source->cloneContentsTo(clone);

        return clone;
    }

    Graph &Design::importGraph(const Graph &source, std::string newName)
    {
        Graph &destination = createGraph(std::move(newName));
        source.cloneContentsTo(destination);
        return destination;
    }

    Design Design::clone() const
    {
        Design cloned;
        for (const auto &name : graphOrder_)
        {
            const Graph *source = findGraph(name);
            if (!source)
            {
                throw std::runtime_error("Graph not found during design clone: " + name);
            }
            Graph &dest = cloned.createGraph(name);
            source->cloneContentsTo(dest);
        }

        for (const auto &name : graphOrder_)
        {
            Graph *dest = cloned.findGraph(name);
            if (!dest)
            {
                throw std::runtime_error("Graph missing during design clone alias copy: " + name);
            }
            for (const auto &alias : aliasesForGraph(name))
            {
                cloned.registerGraphAlias(alias, *dest);
            }
        }

        for (const auto &name : topGraphs_)
        {
            cloned.markAsTop(name);
        }

        for (const auto sym : declaredSymbols_)
        {
            if (!sym.valid())
            {
                continue;
            }
            std::string_view text = symbolText(sym);
            if (text.empty())
            {
                throw std::runtime_error("Declared symbol text is empty during design clone");
            }
            SymbolId dstSym = cloned.internSymbol(text);
            if (!dstSym.valid())
            {
                throw std::runtime_error("Failed to clone design declared symbol: " + std::string(text));
            }
            cloned.addDeclaredSymbol(dstSym);
        }

        return cloned;
    }

    Graph *Design::findGraph(std::string_view symbol) noexcept
    {
        std::string key(symbol);
        if (auto it = graphs_.find(key); it != graphs_.end())
        {
            return it->second.get();
        }
        if (auto aliasIt = graphAliasBySymbol_.find(key); aliasIt != graphAliasBySymbol_.end())
        {
            if (auto resolved = graphs_.find(aliasIt->second); resolved != graphs_.end())
            {
                return resolved->second.get();
            }
        }
        return nullptr;
    }

    const Graph *Design::findGraph(std::string_view symbol) const noexcept
    {
        std::string key(symbol);
        if (auto it = graphs_.find(key); it != graphs_.end())
        {
            return it->second.get();
        }
        if (auto aliasIt = graphAliasBySymbol_.find(key); aliasIt != graphAliasBySymbol_.end())
        {
            if (auto resolved = graphs_.find(aliasIt->second); resolved != graphs_.end())
            {
                return resolved->second.get();
            }
        }
        return nullptr;
    }

    SymbolId Design::internSymbol(std::string_view text)
    {
        touch();
        return designSymbols_.intern(text);
    }

    SymbolId Design::lookupSymbol(std::string_view text) const
    {
        return designSymbols_.lookup(text);
    }

    std::string_view Design::symbolText(SymbolId id) const
    {
        if (!id.valid())
        {
            return std::string_view{};
        }
        return designSymbols_.text(id);
    }

    void Design::sortGraphOrder()
    {
        if (!std::is_sorted(graphOrder_.begin(), graphOrder_.end()))
        {
            std::sort(graphOrder_.begin(), graphOrder_.end());
            touch();
        }
    }

    void Design::addDeclaredSymbol(SymbolId sym)
    {
        touch();
        if (!sym.valid())
        {
            throw std::runtime_error("Declared symbol is invalid");
        }
        if (!designSymbols_.valid(sym))
        {
            throw std::runtime_error("Declared symbol is not in the design symbol table");
        }
        if (declaredSymbolSet_.insert(sym.value).second)
        {
            declaredSymbols_.push_back(sym);
        }
    }

    bool Design::removeDeclaredSymbol(SymbolId sym)
    {
        touch();
        if (!sym.valid())
        {
            throw std::runtime_error("Declared symbol is invalid");
        }
        if (!designSymbols_.valid(sym))
        {
            throw std::runtime_error("Declared symbol is not in the design symbol table");
        }
        if (declaredSymbolSet_.erase(sym.value) == 0)
        {
            return false;
        }
        auto it = std::remove_if(declaredSymbols_.begin(), declaredSymbols_.end(),
                                 [&](SymbolId entry) { return entry == sym; });
        if (it != declaredSymbols_.end())
        {
            declaredSymbols_.erase(it, declaredSymbols_.end());
        }
        return true;
    }

    void Design::clearDeclaredSymbols()
    {
        touch();
        declaredSymbols_.clear();
        declaredSymbolSet_.clear();
    }

    bool Design::isDeclaredSymbol(SymbolId sym) const noexcept
    {
        if (!sym.valid())
        {
            return false;
        }
        return declaredSymbolSet_.find(sym.value) != declaredSymbolSet_.end();
    }

    std::span<const SymbolId> Design::declaredSymbols() const noexcept
    {
        return std::span<const SymbolId>(declaredSymbols_.data(), declaredSymbols_.size());
    }

    std::vector<std::string> Design::aliasesForGraph(std::string_view symbol) const
    {
        std::vector<std::string> aliases;
        for (const auto &entry : graphAliasBySymbol_)
        {
            if (entry.second == symbol)
            {
                aliases.push_back(entry.first);
            }
        }
        std::sort(aliases.begin(), aliases.end());
        aliases.erase(std::unique(aliases.begin(), aliases.end()), aliases.end());
        return aliases;
    }

    void Design::registerGraphAlias(std::string alias, Graph &graph)
    {
        touch();
        if (alias.empty())
        {
            return;
        }
        graphAliasBySymbol_[std::move(alias)] = graph.symbol();
    }

    void Design::markAsTop(std::string_view graphSymbol)
    {
        touch();
        if (!findGraph(graphSymbol))
        {
            throw std::runtime_error("Cannot mark unknown graph as top: " + std::string(graphSymbol));
        }
        auto symbolStr = std::string(graphSymbol);
        if (std::find(topGraphs_.begin(), topGraphs_.end(), symbolStr) == topGraphs_.end())
        {
            topGraphs_.push_back(std::move(symbolStr));
        }
    }

    void Design::unmarkAsTop(std::string_view graphSymbol)
    {
        touch();
        if (!findGraph(graphSymbol))
        {
            throw std::runtime_error("Cannot unmark unknown graph as top: " + std::string(graphSymbol));
        }
        auto symbolStr = std::string(graphSymbol);
        auto it = std::remove(topGraphs_.begin(), topGraphs_.end(), symbolStr);
        if (it != topGraphs_.end())
        {
            topGraphs_.erase(it, topGraphs_.end());
        }
    }

} // namespace wolvrix::lib::core
