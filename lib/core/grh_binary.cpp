#include "core/grh_binary.hpp"
#include "core/op_definition.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::store
{
    namespace
    {
        using namespace core;

        constexpr std::string_view magic("\x89" "GRHB\r\n\x1a", 8);
        constexpr std::string_view footer("GRHBEND\0", 8);
        constexpr uint32_t plainVersion = 2;
        constexpr uint32_t semanticVersion = 3;
        static_assert(sizeof(double) == sizeof(uint64_t) && std::numeric_limits<double>::is_iec559);
        static_assert(std::endian::native == std::endian::little ||
                      std::endian::native == std::endian::big);

        [[noreturn]] void invalid(std::string_view message)
        {
            throw std::runtime_error("GRHB: " + std::string(message));
        }

        // The wire layout uses little-endian fixed-width scalars. Variable
        // fields and dense graph-local references have uint32_t lengths/IDs.
        class Writer
        {
        public:
            explicit Writer(std::string &output) : output_(&output) {}
            explicit Writer(std::ofstream &file) : file_(&file) {}

            void bytes(std::string_view value)
            {
                if (value.empty()) {
                    return;
                }
                if (output_) {
                    output_->append(value);
                    return;
                }
                if (value.size() > buffer_.size() - used_) {
                    flush();
                }
                if (value.size() >= buffer_.size()) {
                    writeFile(value);
                    return;
                }
                std::memcpy(buffer_.data() + used_, value.data(), value.size());
                used_ += value.size();
            }

            template<typename T>
            void number(T value)
            {
                static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>);
                auto raw = std::bit_cast<std::array<char, sizeof(T)>>(value);
                if constexpr (std::endian::native == std::endian::big) {
                    std::reverse(raw.begin(), raw.end());
                }
                bytes({raw.data(), raw.size()});
            }

            void count(std::size_t size)
            {
                if (size > std::numeric_limits<uint32_t>::max()) {
                    invalid("collection exceeds uint32 capacity");
                }
                number(static_cast<uint32_t>(size));
            }

            void string(std::string_view value)
            {
                count(value.size());
                bytes(value);
            }

            void flush()
            {
                if (used_) {
                    writeFile({buffer_.data(), used_});
                    used_ = 0;
                }
            }

        private:
            void writeFile(std::string_view value)
            {
                file_->write(value.data(), static_cast<std::streamsize>(value.size()));
                if (!*file_) {
                    invalid("checkpoint write failed");
                }
            }

            std::string *output_ = nullptr;
            std::ofstream *file_ = nullptr;
            std::array<char, 64 * 1024> buffer_{};
            std::size_t used_ = 0;
        };

        class Reader
        {
        public:
            explicit Reader(std::string_view data) : data_(data) {}

            std::string_view bytes(std::size_t size)
            {
                if (size > data_.size()) {
                    invalid("truncated checkpoint");
                }
                const auto value = data_.substr(0, size);
                data_.remove_prefix(size);
                return value;
            }

            template<typename T>
            T number()
            {
                static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>);
                const auto source = bytes(sizeof(T));
                std::array<char, sizeof(T)> raw;
                std::memcpy(raw.data(), source.data(), raw.size());
                if constexpr (std::endian::native == std::endian::big) {
                    std::reverse(raw.begin(), raw.end());
                }
                return std::bit_cast<T>(raw);
            }

            uint32_t count(std::size_t minBytesPerItem)
            {
                const auto size = number<uint32_t>();
                if (size > data_.size() / minBytesPerItem) {
                    invalid("collection count exceeds remaining checkpoint size");
                }
                return size;
            }

            std::string_view string()
            {
                return bytes(number<uint32_t>());
            }

            double real()
            {
                const auto value = std::bit_cast<double>(number<uint64_t>());
                if (!std::isfinite(value)) {
                    invalid("non-finite floating point attribute");
                }
                return value;
            }

            bool boolean()
            {
                const auto value = number<uint8_t>();
                if (value > 1) {
                    invalid("invalid boolean");
                }
                return value != 0;
            }

            bool empty() const noexcept { return data_.empty(); }

        private:
            std::string_view data_;
        };

        std::string_view requireName(std::string_view value)
        {
            if (value.empty()) {
                invalid("missing symbol or name");
            }
            return value;
        }

        // Keys, constant literals and provenance text repeat heavily in the
        // flattened SV graph. Store those in a per-graph dictionary as they
        // are encountered. Entity names are written directly, since they are
        // normally unique and only reused in declaration/group annotations.
        class WriteStrings
        {
        public:
            void write(Writer &writer, std::string_view value, bool copy = false)
            {
                if (value.empty()) {
                    writer.number(uint32_t{0});
                    return;
                }
                if (const auto found = ids_.find(value); found != ids_.end()) {
                    writer.number(found->second);
                    return;
                }
                if (ids_.size() >= std::numeric_limits<uint32_t>::max() - 1) {
                    invalid("string dictionary exceeds uint32 capacity");
                }
                const auto stable = copy ? std::string_view(owned_.emplace_back(value)) : value;
                ids_.emplace(stable, static_cast<uint32_t>(ids_.size() + 1));
                writer.number(newString);
                writer.string(value);
            }

            static constexpr uint32_t newString = std::numeric_limits<uint32_t>::max();

        private:
            std::deque<std::string> owned_;
            std::unordered_map<std::string_view, uint32_t> ids_;
        };

        class ReadStrings
        {
        public:
            std::string_view read(Reader &reader)
            {
                const auto index = reader.number<uint32_t>();
                if (index == WriteStrings::newString) {
                    return values_.emplace_back(requireName(reader.string()));
                }
                if (index >= values_.size()) {
                    invalid("unknown string reference");
                }
                return values_[index];
            }

        private:
            std::vector<std::string_view> values_{std::string_view{}};
        };

        void writeLoc(Writer &writer, WriteStrings &strings, const std::optional<SrcLoc> &source)
        {
            writer.number(static_cast<uint8_t>(source.has_value()));
            if (!source) {
                return;
            }
            // SrcLoc snapshots own their own text. Copy a newly encountered
            // string into the dictionary so it outlives the snapshot.
            strings.write(writer, source->file, true);
            writer.number(source->line);
            writer.number(source->column);
            writer.number(source->endLine);
            writer.number(source->endColumn);
            strings.write(writer, source->origin, true);
            strings.write(writer, source->pass, true);
            strings.write(writer, source->note, true);
        }

        SrcLocView readLoc(Reader &reader, ReadStrings &strings)
        {
            SrcLocView source;
            source.file = strings.read(reader);
            source.line = reader.number<uint32_t>();
            source.column = reader.number<uint32_t>();
            source.endLine = reader.number<uint32_t>();
            source.endColumn = reader.number<uint32_t>();
            source.origin = strings.read(reader);
            source.pass = strings.read(reader);
            source.note = strings.read(reader);
            return source;
        }

        // These tags are part of GRHB v2, independently of the in-memory
        // variant's ordering.
        enum class AttrTag : uint8_t
        {
            Bool = 0,
            Int = 1,
            Double = 2,
            String = 3,
            BoolList = 4,
            IntList = 5,
            DoubleList = 6,
            StringList = 7,
        };

        void writeTag(Writer &writer, AttrTag tag)
        {
            writer.number(static_cast<uint8_t>(tag));
        }

        void writeAttr(Writer &writer, WriteStrings &strings, AttrRef attr)
        {
            strings.write(writer, requireName(attr.key()));
            const auto value = attr.value();
            switch (value.kind()) {
            case AttrValueKind::Bool:
                writeTag(writer, AttrTag::Bool);
                writer.number(static_cast<uint8_t>(value.asBool()));
                break;
            case AttrValueKind::Int:
                writeTag(writer, AttrTag::Int);
                writer.number(value.asInt());
                break;
            case AttrValueKind::Double:
                writeTag(writer, AttrTag::Double);
                writer.number(std::bit_cast<uint64_t>(value.asDouble()));
                break;
            case AttrValueKind::String:
                writeTag(writer, AttrTag::String);
                strings.write(writer, value.asString());
                break;
            case AttrValueKind::BoolList:
                writeTag(writer, AttrTag::BoolList);
                writer.count(value.asBoolList().size());
                for (const bool item : value.asBoolList()) {
                    writer.number(static_cast<uint8_t>(item));
                }
                break;
            case AttrValueKind::IntList:
                writeTag(writer, AttrTag::IntList);
                writer.count(value.asIntList().size());
                for (const auto item : value.asIntList()) {
                    writer.number(item);
                }
                break;
            case AttrValueKind::DoubleList:
                writeTag(writer, AttrTag::DoubleList);
                writer.count(value.asDoubleList().size());
                for (const auto item : value.asDoubleList()) {
                    writer.number(std::bit_cast<uint64_t>(item));
                }
                break;
            case AttrValueKind::StringList:
                writeTag(writer, AttrTag::StringList);
                writer.count(value.asStringList().size());
                for (const auto item : value.asStringList()) {
                    strings.write(writer, item);
                }
                break;
            }
        }

        template<typename T, typename ReadItem>
        std::vector<T> readVector(uint32_t size, ReadItem readItem)
        {
            std::vector<T> fields;
            fields.reserve(size);
            for (uint32_t i = 0; i < size; ++i) {
                fields.emplace_back(readItem());
            }
            return fields;
        }

        AttributeValue readAttr(Reader &reader, ReadStrings &strings)
        {
            switch (static_cast<AttrTag>(reader.number<uint8_t>())) {
            case AttrTag::Bool:
                return reader.boolean();
            case AttrTag::Int:
                return reader.number<int64_t>();
            case AttrTag::Double:
                return reader.real();
            case AttrTag::String:
                return std::string(strings.read(reader));
            case AttrTag::BoolList:
                return readVector<bool>(reader.count(1), [&] { return reader.boolean(); });
            case AttrTag::IntList:
                return readVector<int64_t>(reader.count(8), [&] { return reader.number<int64_t>(); });
            case AttrTag::DoubleList:
                return readVector<double>(reader.count(8), [&] { return reader.real(); });
            case AttrTag::StringList:
                return readVector<std::string>(reader.count(4), [&] { return strings.read(reader); });
            }
            invalid("unknown attribute type");
        }

        uint8_t valueTypeCode(ValueType type)
        {
            switch (type) {
            case ValueType::Logic: return 0;
            case ValueType::Real: return 1;
            case ValueType::String: return 2;
            }
            invalid("unknown value type");
        }

        ValueType readValueType(Reader &reader)
        {
            switch (reader.number<uint8_t>()) {
            case 0: return ValueType::Logic;
            case 1: return ValueType::Real;
            case 2: return ValueType::String;
            }
            invalid("unknown value type");
        }

        template<typename EntityId>
        class EntityReferences
        {
        public:
            explicit EntityReferences(std::span<const EntityId> entities) : live_(entities)
            {
                uint32_t largestIndex = 0;
                for (const auto entity : live_) {
                    largestIndex = std::max(largestIndex, entity.index);
                }
                indices_.resize(static_cast<std::size_t>(largestIndex) + 1);
                uint32_t ordinal = 0;
                for (const auto entity : live_) {
                    indices_[entity.index] = ++ordinal;
                }
            }

            uint32_t get(EntityId entity) const
            {
                if (entity.index >= indices_.size()) {
                    invalid("reference is outside the graph's live entities");
                }
                const auto index = indices_[entity.index];
                if (index == 0 || live_[index - 1] != entity) {
                    invalid("reference is outside the graph's live entities");
                }
                return index;
            }

        private:
            std::span<const EntityId> live_;
            std::vector<uint32_t> indices_;
        };

        class OperationKinds
        {
        public:
            void collect(const Graph &graph)
            {
                for (const auto op : graph.operations()) {
                    const auto kind = graph.opKind(op);
                    if (ids_.contains(kind)) {
                        continue;
                    }
                    const auto *definition = findOpDefinition(kind);
                    if (!definition) {
                        invalid("unknown operation kind");
                    }
                    if (names_.size() == std::numeric_limits<uint16_t>::max() + 1u) {
                        invalid("operation kinds exceed uint16 capacity");
                    }
                    ids_.emplace(kind, static_cast<uint16_t>(names_.size()));
                    names_.push_back(definition->name);
                }
            }

            void write(Writer &writer) const
            {
                writer.count(names_.size());
                for (const auto name : names_) {
                    writer.string(name);
                }
            }

            uint16_t get(OperationKind kind) const { return ids_.at(kind); }

        private:
            std::unordered_map<OperationKind, uint16_t> ids_;
            std::vector<std::string_view> names_;
        };

        template<typename EntityId>
        EntityId readEntityRef(Reader &reader, std::span<const EntityId> entities, bool allowEmpty = false)
        {
            const auto index = reader.number<uint32_t>();
            if (index == 0 && allowEmpty) {
                return {};
            }
            if (index == 0 || index > entities.size()) {
                invalid("unknown graph entity reference");
            }
            return entities[index - 1];
        }

        void writeSemantics(Writer &writer, WriteStrings &strings, const Graph &graph,
                            const EntityReferences<ValueId> &valueRefs)
        {
            const auto *tree = graph.semanticTree();
            writer.number(static_cast<uint8_t>(tree != nullptr));
            if (!tree) {
                return;
            }
            const auto errors = graph.validateSemanticTree();
            if (!errors.empty()) {
                invalid("invalid SemanticTree in " + graph.symbol() + ": " + errors.front());
            }
            writer.string(tree->sourceUnit());
            writer.string(tree->circuit());
            writer.string(tree->pathName(tree->root()));
            writer.number(static_cast<uint8_t>(tree->namesFlattened()));

            // Slot order keeps Path and Node IDs stable. An empty name marks
            // a hole. Each table extends to its allocation watermark.
            writer.count(tree->pathCapacity() - 2);
            for (SemanticPathId id = 2; id < tree->pathCapacity(); ++id) {
                const bool present = tree->pathContains(id);
                writer.string(present ? tree->pathName(id) : std::string_view{});
                if (present) {
                    writer.number(tree->pathEntry(id).parent);
                }
            }
            writer.count(tree->nextNodeId() - 1);
            for (SemanticId id = 1; id < tree->nextNodeId(); ++id) {
                const bool present = tree->contains(id);
                writer.string(present ? tree->name(id) : std::string_view{});
                if (present) {
                    writer.number(tree->node(id).parent);
                }
            }

            const auto writeOwners = [&](std::span<const SemanticId> owners) {
                writer.count(owners.size());
                for (const auto id : owners) writer.number(id);
            };
            for (const auto value : graph.values()) writeOwners(graph.valueSemanticIds(value));
            for (const auto op : graph.operations()) writeOwners(graph.opSemanticIds(op));

            const EntityReferences opRefs(graph.operations());
            const auto writeValueRef = [&](ValueId id) { writer.number(id ? valueRefs.get(id) : 0); };
            const auto writeOpRef = [&](OperationId id) { writer.number(id ? opRefs.get(id) : 0); };
            const auto boundaries = graph.semanticBoundaryUses();
            writer.count(std::ranges::count_if(boundaries, [](const SemanticBoundaryUse &use) {
                return use.source && use.target;
            }));
            for (const auto &use : boundaries) {
                if (!use.source || !use.target) continue;
                writer.number(use.source);
                writer.number(use.target);
                writeValueRef(use.value);
                writeOpRef(use.user);
                writer.number(use.operandIndex);
                strings.write(writer, requireName(use.kind));
            }

            const auto writeIntList = [&](std::span<const int64_t> items) {
                writer.count(items.size());
                for (const auto item : items) writer.number(item);
            };
            const auto bindings = graph.semanticBindings();
            writer.count(bindings.size());
            for (const auto &binding : bindings) {
                writer.number(binding.semantic);
                strings.write(writer, toString(binding.role));
                writeValueRef(binding.value);
                writeOpRef(binding.operation);
                writeIntList(binding.projection);
                writeIntList(binding.shape);
                writeIntList(binding.shapeFieldDepths);
                writer.number(binding.sourceWidth);
                writer.number(static_cast<uint8_t>(binding.sourceSigned));
                writer.number(binding.sourceBitOffset);
                writer.number(binding.sourceBitWidth);
            }
        }

        void writeGraph(Writer &writer, const Graph &graph, const OperationKinds &kinds, uint32_t version)
        {
            WriteStrings strings;
            const EntityReferences refs(graph.values());
            writer.string(requireName(graph.symbol()));
            writer.count(graph.values().size());
            writer.count(graph.operations().size());

            writer.count(graph.declaredSymbols().size());
            for (const auto sym : graph.declaredSymbols()) {
                writer.string(requireName(graph.symbolText(sym)));
            }
            std::vector<const AttrKV *> metadata;
            metadata.reserve(graph.metadata().size());
            for (const auto &attr : graph.metadata()) {
                metadata.push_back(&attr);
            }
            std::sort(metadata.begin(), metadata.end(), [](const auto *a, const auto *b) {
                return a->key < b->key;
            });
            writer.count(metadata.size());
            for (const auto *attr : metadata) {
                writeAttr(writer, strings, AttrRef(attr->key, &attr->value));
            }
            writer.count(graph.generateGroups().size());
            for (const auto &group : graph.generateGroups()) {
                writer.string(requireName(graph.symbolText(group.scope)));
                writer.string(requireName(graph.symbolText(group.name)));
                writer.count(group.symbols.size());
                for (const auto sym : group.symbols) {
                    writer.string(requireName(graph.symbolText(sym)));
                }
            }

            for (const auto value : graph.values()) {
                writer.string(graph.symbolText(graph.valueSymbol(value)));
                writer.number(graph.valueWidth(value));
                writer.number(valueTypeCode(graph.valueType(value)));
                const auto domain = graph.valueDomain(value);
                if (domain != LogicDomain::TwoState && domain != LogicDomain::FourState) {
                    invalid("unknown logic domain");
                }
                const uint8_t flags = (graph.valueSigned(value) ? 1 : 0) |
                                      (domain == LogicDomain::FourState ? 2 : 0);
                writer.number(flags);
                const auto shape = graph.valueShape(value);
                writer.count(shape.size());
                for (const auto dim : shape) {
                    writer.number(dim);
                }
                writeLoc(writer, strings, graph.valueSrcLoc(value));
            }

            for (const auto op : graph.operations()) {
                writer.string(graph.symbolText(graph.operationSymbol(op)));
                writer.number(kinds.get(graph.opKind(op)));
                const auto operands = graph.opOperands(op);
                writer.count(operands.size());
                for (const auto value : operands) {
                    writer.number(refs.get(value));
                }
                const auto results = graph.opResults(op);
                writer.count(results.size());
                for (const auto value : results) {
                    writer.number(refs.get(value));
                }
                const auto attrs = graph.opAttrRange(op);
                writer.count(attrs.size());
                for (const auto attr : attrs) {
                    writeAttr(writer, strings, attr);
                }
                writeLoc(writer, strings, graph.opSrcLoc(op));
            }

            for (const auto ports : {graph.inputPorts(), graph.outputPorts()}) {
                writer.count(ports.size());
                for (const auto &port : ports) {
                    writer.string(requireName(port.name));
                    writer.number(refs.get(port.value));
                }
            }
            writer.count(graph.inoutPorts().size());
            for (const auto &port : graph.inoutPorts()) {
                writer.string(requireName(port.name));
                writer.number(refs.get(port.in));
                writer.number(refs.get(port.out));
                writer.number(refs.get(port.oe));
            }
            if (version >= semanticVersion) {
                writeSemantics(writer, strings, graph, refs);
            }
        }

        template<typename ReadEntry>
        void readAttributes(Reader &reader, ReadStrings &strings, uint32_t count, ReadEntry readEntry)
        {
            std::string_view previous;
            for (uint32_t i = 0; i < count; ++i) {
                const auto key = requireName(strings.read(reader));
                if (key <= previous) {
                    invalid("attribute keys are duplicated or out of order");
                }
                previous = key;
                readEntry(key, readAttr(reader, strings));
            }
        }

        void readSemanticPaths(Reader &reader, SemanticTree &tree)
        {
            struct PathRecord {
                std::string_view name;
                SemanticPathId parent = 0;
                bool visited = false;
            };
            const auto count = reader.count(4);
            if (count > std::numeric_limits<SemanticPathId>::max() - 2) {
                invalid("too many semantic Path slots");
            }
            std::vector<PathRecord> paths(static_cast<std::size_t>(count) + 2);
            for (SemanticPathId id = 2; id < paths.size(); ++id) {
                auto &path = paths[id];
                path.name = reader.string();
                if (!path.name.empty()) path.parent = reader.number<SemanticPathId>();
            }
            // Parent IDs can be greater than their child IDs. Restore each
            // chain in root-to-leaf order and reject detached paths and cycles.
            std::vector<SemanticPathId> pending;
            for (SemanticPathId id = 2; id < paths.size(); ++id) {
                if (paths[id].name.empty()) continue;
                auto current = id;
                while (!tree.pathContains(current)) {
                    if (current < 2 || current >= paths.size() || paths[current].name.empty()) {
                        invalid("semantic Path has an unknown parent");
                    }
                    auto &path = paths[current];
                    if (path.visited) invalid("semantic Path cycle");
                    path.visited = true;
                    pending.push_back(current);
                    current = path.parent;
                }
                while (!pending.empty()) {
                    const auto child = pending.back();
                    pending.pop_back();
                    tree.importPath(child, paths[child].parent, paths[child].name);
                }
            }
            tree.setNextPathId(count + 2);
        }

        void readSemantics(Reader &reader, ReadStrings &strings, Graph &graph, std::span<const ValueId> values)
        {
            if (!reader.boolean()) {
                return;
            }
            std::string sourceUnit(reader.string());
            std::string circuit(reader.string());
            std::string module(requireName(reader.string()));
            const bool flattened = reader.boolean();
            auto &tree = graph.getOrCreateSemanticTree(std::move(sourceUnit), std::move(circuit), std::move(module));
            readSemanticPaths(reader, tree);
            const auto nodeSlots = reader.count(4);
            if (nodeSlots == std::numeric_limits<SemanticId>::max()) {
                invalid("too many semantic Node slots");
            }
            for (SemanticId id = 1; id <= nodeSlots; ++id) {
                const auto name = reader.string();
                if (!name.empty()) tree.importNode(id, reader.number<SemanticPathId>(), name);
            }
            tree.setNextNodeId(nodeSlots + 1);
            tree.setNamesFlattened(flattened);

            std::vector<SemanticId> owners;
            const auto readOwners = [&](auto entity, auto setIds, auto getIds) {
                const auto count = reader.count(4);
                if (!count) return;
                owners.clear();
                owners.reserve(count);
                for (uint32_t i = 0; i < count; ++i) owners.push_back(reader.number<SemanticId>());
                (graph.*setIds)(entity, owners);
                if ((graph.*getIds)(entity).size() != count) invalid("duplicate semantic owner");
            };
            for (const auto value : values) readOwners(value, &Graph::setValueSemanticIds, &Graph::valueSemanticIds);
            const auto operations = graph.operations();
            for (const auto op : operations) readOwners(op, &Graph::setOpSemanticIds, &Graph::opSemanticIds);

            const auto boundaries = reader.count(24);
            graph.reserveSemanticBoundaryUses(boundaries);
            for (uint32_t i = 0; i < boundaries; ++i) {
                SemanticBoundaryUse use;
                use.source = reader.number<SemanticId>();
                use.target = reader.number<SemanticId>();
                use.value = readEntityRef(reader, values, true);
                use.user = readEntityRef(reader, operations, true);
                use.operandIndex = reader.number<uint32_t>();
                use.kind = requireName(strings.read(reader));
                graph.appendSemanticBoundaryUse(std::move(use));
            }
            const auto readIntList = [&] {
                return readVector<int64_t>(reader.count(8), [&] { return reader.number<int64_t>(); });
            };
            const auto bindings = reader.count(41);
            for (uint32_t i = 0; i < bindings; ++i) {
                SemanticBinding binding;
                binding.semantic = reader.number<SemanticId>();
                const auto role = parseSemanticBindingRole(strings.read(reader));
                if (!role) invalid("unknown semantic binding role");
                binding.role = *role;
                binding.value = readEntityRef(reader, values, true);
                binding.operation = readEntityRef(reader, operations, true);
                binding.projection = readIntList();
                binding.shape = readIntList();
                binding.shapeFieldDepths = readIntList();
                binding.sourceWidth = reader.number<int32_t>();
                binding.sourceSigned = reader.boolean();
                binding.sourceBitOffset = reader.number<int32_t>();
                binding.sourceBitWidth = reader.number<int32_t>();
                graph.addSemanticBinding(std::move(binding));
            }
            const auto errors = graph.validateSemanticTree();
            if (!errors.empty()) {
                invalid("invalid SemanticTree in " + graph.symbol() + ": " + errors.front());
            }
        }

        Graph &readGraph(Reader &reader, Design &design, std::span<const OperationKind> kinds, uint32_t version)
        {
            ReadStrings strings;
            const auto name = requireName(reader.string());
            if (design.findGraph(name)) {
                invalid("duplicate graph name");
            }
            Graph &graph = design.createGraph(std::string(name));
            constexpr std::size_t minValueBytes = 15;
            constexpr std::size_t minOpBytes = 19;
            const auto valueCount = reader.count(minValueBytes);
            const auto opCount = reader.count(minOpBytes);
            const auto declaredCount = reader.count(4);
            graph.reserveValueCapacity(valueCount);
            graph.reserveOperationCapacity(opCount);
            graph.reserveDeclaredSymbolCapacity(declaredCount);

            auto intern = [&](std::string_view name) {
                const auto symbol = graph.internSymbol(requireName(name));
                if (!symbol.valid()) {
                    invalid("name is already bound to a value or operation");
                }
                return symbol;
            };
            for (uint32_t i = 0; i < declaredCount; ++i) {
                const auto sym = intern(reader.string());
                if (graph.isDeclaredSymbol(sym)) {
                    invalid("duplicate graph declaration");
                }
                graph.addDeclaredSymbol(sym);
            }
            readAttributes(reader, strings, reader.count(6), [&](auto key, auto value) {
                graph.setMetadata(key, std::move(value));
            });
            const auto groupCount = reader.count(12);
            for (uint32_t i = 0; i < groupCount; ++i) {
                const auto scope = intern(reader.string());
                const auto name = intern(reader.string());
                const auto group = graph.addGenerateGroup(scope, name);
                const auto members = reader.count(4);
                for (uint32_t i = 0; i < members; ++i) {
                    graph.addGenerateGroupSymbol(group, intern(reader.string()));
                }
            }

            std::vector<ValueId> values;
            values.reserve(valueCount);
            std::vector<int64_t> shape;
            for (uint32_t i = 0; i < valueCount; ++i) {
                const auto name = reader.string();
                const auto width = reader.number<int32_t>();
                const auto type = readValueType(reader);
                const auto flags = reader.number<uint8_t>();
                if (flags & ~uint8_t{3}) {
                    invalid("unknown value flags");
                }
                const auto domain = (flags & 2) ? LogicDomain::FourState : LogicDomain::TwoState;
                const bool isSigned = (flags & 1) != 0;
                if (type != ValueType::Logic && (width != 1 || isSigned || domain != LogicDomain::FourState)) {
                    invalid("invalid nonlogic value fields");
                }
                const auto rank = reader.count(8);
                shape.clear();
                shape.reserve(rank);
                for (uint32_t i = 0; i < rank; ++i) {
                    shape.push_back(reader.number<int64_t>());
                }
                const auto sym = name.empty() ? SymbolId::invalid() : intern(name);
                const auto value = graph.createTemporaryValue(sym, width, isSigned, type, shape, domain);
                if (reader.boolean()) {
                    graph.setValueSrcLocView(value, readLoc(reader, strings));
                }
                values.push_back(value);
            }

            const std::span<const ValueId> valueTable(values);
            const auto valueRef = [&] { return readEntityRef(reader, valueTable); };
            for (uint32_t i = 0; i < opCount; ++i) {
                const auto name = reader.string();
                const auto kind = reader.number<uint16_t>();
                if (kind >= kinds.size()) {
                    invalid("unknown operation kind reference");
                }
                const auto op = name.empty() ? graph.createTemporaryOperation(kinds[kind])
                                             : graph.createOperation(kinds[kind], intern(name));
                const auto operands = reader.count(4);
                graph.reserveOpOperandCapacity(op, operands);
                for (uint32_t i = 0; i < operands; ++i) {
                    graph.addOperand(op, valueRef());
                }
                const auto results = reader.count(4);
                graph.reserveOpResultCapacity(op, results);
                for (uint32_t i = 0; i < results; ++i) {
                    graph.addResult(op, valueRef());
                }
                const auto attrs = reader.count(6);
                graph.reserveOpAttrCapacity(op, attrs);
                readAttributes(reader, strings, attrs, [&](auto key, auto value) {
                    graph.setAttr(op, key, std::move(value));
                });
                if (reader.boolean()) {
                    graph.setOpSrcLocView(op, readLoc(reader, strings));
                }
            }

            auto readPorts = [&] {
                std::unordered_set<std::string_view> names;
                return readVector<Port>(reader.count(8), [&] {
                    const auto name = requireName(reader.string());
                    if (!names.insert(name).second) {
                        invalid("duplicate port");
                    }
                    return Port{std::string(name), valueRef()};
                });
            };
            if (const auto inputs = readPorts(); !inputs.empty()) {
                graph.bindInputPorts(inputs);
            }
            if (const auto outputs = readPorts(); !outputs.empty()) {
                graph.bindOutputPorts(outputs);
            }
            std::unordered_set<std::string_view> inoutNames;
            const auto inouts = readVector<InoutPort>(reader.count(16), [&] {
                const auto name = requireName(reader.string());
                if (!inoutNames.insert(name).second) {
                    invalid("duplicate inout port");
                }
                return InoutPort{std::string(name), valueRef(), valueRef(), valueRef()};
            });
            if (!inouts.empty()) {
                graph.bindInoutPorts(inouts);
            }
            if (version >= semanticVersion) {
                readSemantics(reader, strings, graph, valueTable);
            }
            return graph;
        }

        void writeDesign(Writer &writer, const Design &design, std::span<const Graph *const> topGraphs)
        {
            std::vector<const Graph *> graphs;
            graphs.reserve(design.graphs().size());
            for (const auto &name : design.graphOrder()) {
                graphs.push_back(design.graphs().at(name).get());
            }

            OperationKinds kinds;
            auto version = plainVersion;
            for (const auto *graph : graphs) {
                kinds.collect(*graph);
                if (graph->semanticTree()) version = semanticVersion;
            }

            writer.bytes(magic);
            writer.number(version);
            kinds.write(writer);
            writer.count(graphs.size());
            for (const auto *graph : graphs) {
                writeGraph(writer, *graph, kinds, version);
            }

            writer.count(design.declaredSymbols().size());
            for (const auto sym : design.declaredSymbols()) {
                writer.string(requireName(design.symbolText(sym)));
            }
            for (const auto *graph : graphs) {
                const auto aliases = design.aliasesForGraph(graph->symbol());
                writer.count(aliases.size());
                for (const auto &alias : aliases) {
                    writer.string(requireName(alias));
                }
            }

            std::vector<const Graph *> marked;
            if (topGraphs.empty()) {
                marked.reserve(design.topGraphs().size());
                for (const auto &name : design.topGraphs()) {
                    marked.push_back(design.findGraph(name));
                }
                topGraphs = marked;
            }
            writer.count(topGraphs.size());
            std::unordered_set<const Graph *> seenTops;
            for (const auto *graph : topGraphs) {
                if (!graph || design.findGraph(graph->symbol()) != graph) {
                    invalid("top graph is not part of this design");
                }
                if (!seenTops.insert(graph).second) {
                    invalid("duplicate top graph");
                }
                writer.string(requireName(graph->symbol()));
            }
            writer.bytes(footer);
            writer.flush();
        }

        Design readDesign(std::string_view data)
        {
            Reader header(data);
            if (header.bytes(magic.size()) != magic) {
                invalid("invalid signature");
            }
            const auto version = header.number<uint32_t>();
            if (version != plainVersion && version != semanticVersion) {
                invalid("unsupported version " + std::to_string(version));
            }
            if (data.size() < magic.size() + sizeof(version) + footer.size() || !data.ends_with(footer)) {
                invalid("truncated checkpoint or invalid footer");
            }
            data.remove_prefix(magic.size() + sizeof(version));
            data.remove_suffix(footer.size());
            Reader reader(data);

            const auto kindCount = reader.count(4);
            if (kindCount > std::numeric_limits<uint16_t>::max() + 1u) {
                invalid("operation kinds exceed uint16 capacity");
            }
            std::unordered_set<OperationKind> seenKinds;
            const auto kinds = readVector<OperationKind>(kindCount, [&] {
                const auto name = requireName(reader.string());
                const auto kind = findDialectOperation(name);
                if (!kind) {
                    invalid("unknown operation " + std::string(name));
                }
                if (!seenKinds.insert(*kind).second) {
                    invalid("duplicate operation type");
                }
                return *kind;
            });

            Design design;
            const auto graphCount = reader.count(36);
            std::vector<Graph *> graphs;
            graphs.reserve(graphCount);
            for (uint32_t i = 0; i < graphCount; ++i) {
                graphs.push_back(&readGraph(reader, design, kinds, version));
            }
            const auto declaredCount = reader.count(4);
            for (uint32_t i = 0; i < declaredCount; ++i) {
                const auto name = requireName(reader.string());
                const auto sym = design.internSymbol(name);
                if (design.isDeclaredSymbol(sym)) {
                    invalid("duplicate design declaration");
                }
                design.addDeclaredSymbol(sym);
            }
            std::unordered_set<std::string_view> seenAliases;
            for (auto *graph : graphs) {
                const auto aliasCount = reader.count(4);
                for (uint32_t i = 0; i < aliasCount; ++i) {
                    const auto alias = requireName(reader.string());
                    if (!seenAliases.insert(alias).second) {
                        invalid("duplicate graph alias");
                    }
                    design.registerGraphAlias(std::string(alias), *graph);
                }
            }
            const auto topCount = reader.count(4);
            std::unordered_set<const Graph *> seenTops;
            for (uint32_t i = 0; i < topCount; ++i) {
                const auto top = requireName(reader.string());
                const auto *graph = design.findGraph(top);
                if (!graph || top != graph->symbol()) {
                    invalid("unknown top graph");
                }
                if (!seenTops.insert(graph).second) {
                    invalid("duplicate top graph");
                }
                design.markAsTop(top);
            }
            if (!reader.empty()) {
                invalid("unexpected data before footer");
            }

            for (const auto *graph : graphs) {
                for (const auto op : graph->operations()) {
                    auto problem = verifyOpDefinition(*graph, op);
                    if (problem.empty()) {
                        const auto *definition = findOpDefinition(graph->opKind(op));
                        problem = definition->verifyInGraph(design, *graph, op);
                    }
                    if (!problem.empty()) {
                        invalid(graph->symbol() + ": " + graph->operationDisplayName(op) + ": " + problem);
                    }
                }
            }
            return design;
        }
    }

    bool isBinaryGrh(std::string_view data) noexcept
    {
        return data.starts_with(magic.substr(0, 5));
    }

    std::string serializeDesignBinary(const core::Design &design,
                                      std::span<const core::Graph *const> topGraphs)
    {
        std::string result;
        Writer writer(result);
        writeDesign(writer, design, topGraphs);
        return result;
    }

    core::Design deserializeDesignBinary(std::string_view data)
    {
        try {
            return readDesign(data);
        } catch (const std::logic_error &error) {
            invalid(error.what());
        }
    }

    void storeDesignBinaryFile(const core::Design &design, const std::filesystem::path &path,
                               std::span<const core::Graph *const> topGraphs)
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file) {
            invalid("cannot open " + path.string());
        }
        Writer writer(file);
        writeDesign(writer, design, topGraphs);
        file.close();
        if (!file) {
            invalid("cannot close " + path.string());
        }
    }

    core::Design loadDesignBinaryFile(const std::filesystem::path &path)
    {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) {
            invalid("cannot open " + path.string());
        }
        const auto size = static_cast<std::streamoff>(file.tellg());
        if (size < 0 || static_cast<uintmax_t>(size) > std::string{}.max_size() ||
            size > std::numeric_limits<std::streamsize>::max()) {
            invalid("invalid checkpoint file size");
        }
        std::string data(static_cast<std::size_t>(size), '\0');
        file.seekg(0);
        file.read(data.data(), static_cast<std::streamsize>(size));
        if (!file) {
            invalid("cannot read " + path.string());
        }
        return deserializeDesignBinary(data);
    }
}
