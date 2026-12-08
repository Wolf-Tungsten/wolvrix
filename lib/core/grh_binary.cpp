#include "core/grh_binary.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::store
{

    namespace
    {
        constexpr char kMagic[8] = {'\x89', 'G', 'R', 'H', 'B', '\r', '\n', '\x1a'};
        constexpr char kFooter[8] = {'G', 'R', 'H', 'B', 'E', 'N', 'D', '\0'};
        constexpr uint32_t kFormatVersion = 1u;

        class BinWriter
        {
        public:
            explicit BinWriter(std::size_t reserveBytes = 1024)
            {
                buf_.reserve(reserveBytes);
            }

            void writeBytes(const void *src, std::size_t n)
            {
                if (n == 0)
                {
                    return;
                }
                const std::size_t oldSize = buf_.size();
                buf_.resize(oldSize + n);
                std::memcpy(buf_.data() + oldSize, src, n);
            }

            template <typename T>
            void writePod(const T &val)
            {
                static_assert(std::is_trivially_copyable_v<T>);
                writeBytes(&val, sizeof(T));
            }

            void writeString(std::string_view s)
            {
                if (s.size() > std::numeric_limits<uint32_t>::max())
                {
                    throw std::runtime_error("GRHB string exceeds uint32_t length");
                }
                writePod(static_cast<uint32_t>(s.size()));
                writeBytes(s.data(), s.size());
            }

            std::string take() { return std::move(buf_); }

        private:
            std::string buf_;
        };

        class BinReader
        {
        public:
            explicit BinReader(std::string_view data) : data_(data) {}

            std::size_t pos() const noexcept { return pos_; }
            std::size_t size() const noexcept { return data_.size(); }

            void readBytes(void *dst, std::size_t n)
            {
                if (n > data_.size() - pos_)
                {
                    throw std::runtime_error("Unexpected EOF while reading binary GRH (.grhb)");
                }
                if (n > 0)
                {
                    std::memcpy(dst, data_.data() + pos_, n);
                    pos_ += n;
                }
            }

            template <typename T>
            T readPod()
            {
                static_assert(std::is_trivially_copyable_v<T>);
                T val{};
                readBytes(&val, sizeof(T));
                return val;
            }

            std::string_view readStringView()
            {
                const uint32_t len = readPod<uint32_t>();
                if (len > data_.size() - pos_)
                {
                    throw std::runtime_error("Unexpected EOF reading string in binary GRH (.grhb)");
                }
                std::string_view out(data_.data() + pos_, len);
                pos_ += len;
                return out;
            }

            std::string_view readRawSlice(std::size_t len)
            {
                if (len > data_.size() - pos_)
                {
                    throw std::runtime_error("Unexpected EOF reading raw bytes in binary GRH (.grhb)");
                }
                std::string_view out(data_.data() + pos_, len);
                pos_ += len;
                return out;
            }

        private:
            std::string_view data_;
            std::size_t pos_ = 0;
        };

        struct SrcLocKey
        {
            uint32_t file = 0;
            uint32_t line = 0;
            uint32_t column = 0;
            uint32_t endLine = 0;
            uint32_t endColumn = 0;
            uint32_t origin = 0;
            uint32_t pass = 0;
            uint32_t note = 0;

            bool operator==(const SrcLocKey &o) const noexcept
            {
                return file == o.file && line == o.line && column == o.column &&
                       endLine == o.endLine && endColumn == o.endColumn &&
                       origin == o.origin && pass == o.pass && note == o.note;
            }
        };

        struct SrcLocKeyHash
        {
            std::size_t operator()(const SrcLocKey &k) const noexcept
            {
                auto mix = [](std::size_t seed, uint32_t v) -> std::size_t {
                    return seed ^ (static_cast<std::size_t>(v) + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
                };
                std::size_t h = 0;
                h = mix(h, k.file);
                h = mix(h, k.line);
                h = mix(h, k.column);
                h = mix(h, k.endLine);
                h = mix(h, k.endColumn);
                h = mix(h, k.origin);
                h = mix(h, k.pass);
                h = mix(h, k.note);
                return h;
            }
        };

        bool isEmptySrcLoc(const wolvrix::lib::grh::SrcLoc &loc) noexcept
        {
            return loc.file.empty() && loc.line == 0 && loc.column == 0 &&
                   loc.endLine == 0 && loc.endColumn == 0 &&
                   loc.origin.empty() && loc.pass.empty() && loc.note.empty();
        }

        template <typename Seq>
        void writePackedStringPool(BinWriter &w, const Seq &pool)
        {
            const uint32_t count = static_cast<uint32_t>(pool.size());
            w.writePod(count);
            uint64_t totalBytes = 0;
            for (const auto &s : pool)
            {
                totalBytes += s.size();
            }
            w.writePod(totalBytes);
            for (const auto &s : pool)
            {
                w.writePod(static_cast<uint32_t>(s.size()));
            }
            for (const auto &s : pool)
            {
                w.writeBytes(s.data(), s.size());
            }
        }

        void writePackedStringViewPool(BinWriter &w, const std::vector<std::string_view> &pool)
        {
            const uint32_t count = static_cast<uint32_t>(pool.size());
            w.writePod(count);
            uint64_t totalBytes = 0;
            for (std::string_view s : pool)
            {
                totalBytes += s.size();
            }
            w.writePod(totalBytes);
            for (std::string_view s : pool)
            {
                w.writePod(static_cast<uint32_t>(s.size()));
            }
            for (std::string_view s : pool)
            {
                w.writeBytes(s.data(), s.size());
            }
        }

        std::vector<std::string_view> readPackedStringPool(BinReader &r)
        {
            const uint32_t count = r.readPod<uint32_t>();
            const uint64_t totalBytes = r.readPod<uint64_t>();
            std::vector<uint32_t> lengths(count);
            if (count > 0)
            {
                r.readBytes(lengths.data(), static_cast<std::size_t>(count) * sizeof(uint32_t));
            }
            const std::string_view raw = r.readRawSlice(static_cast<std::size_t>(totalBytes));
            std::vector<std::string_view> out;
            out.reserve(count);
            std::size_t offset = 0;
            for (uint32_t len : lengths)
            {
                if (len > raw.size() - offset)
                {
                    throw std::runtime_error("Corrupt string pool length in binary GRH (.grhb)");
                }
                out.emplace_back(raw.data() + offset, len);
                offset += len;
            }
            if (offset != raw.size())
            {
                throw std::runtime_error("Corrupt string pool size mismatch in binary GRH (.grhb)");
            }
            return out;
        }

    } // namespace

    bool isBinaryGrh(std::string_view data) noexcept
    {
        return data.size() >= 5 &&
               data[0] == kMagic[0] &&
               data[1] == kMagic[1] &&
               data[2] == kMagic[2] &&
               data[3] == kMagic[3] &&
               data[4] == kMagic[4];
    }

    std::string serializeDesignBinary(const wolvrix::lib::grh::Design &design,
                                      std::span<const wolvrix::lib::grh::Graph *const> topGraphs)
    {
        using namespace wolvrix::lib::grh;

        std::size_t estBytes = 4096;
        for (const std::string &name : design.graphOrder())
        {
            if (const Graph *g = design.findGraph(name))
            {
                estBytes += g->values().size() * 28 + g->operations().size() * 44;
            }
        }
        BinWriter w(estBytes);

        // 1. Header
        w.writeBytes(kMagic, sizeof(kMagic));
        w.writePod(kFormatVersion);
        w.writePod(uint32_t{0});

        // 2. Enum tables (immune to enum renumbering)
        constexpr uint32_t kNumOpKinds = static_cast<uint32_t>(OperationKind::kBehaviorComputeGroup) + 1u;
        w.writePod(kNumOpKinds);
        for (uint32_t i = 0; i < kNumOpKinds; ++i)
        {
            w.writeString(toString(static_cast<OperationKind>(i)));
        }
        constexpr uint32_t kNumValueTypes = 3u;
        w.writePod(kNumValueTypes);
        for (uint32_t i = 0; i < kNumValueTypes; ++i)
        {
            w.writeString(toString(static_cast<ValueType>(i)));
        }

        // 3. Design metadata: declaredSymbols, tops, aliases
        const auto designDeclared = design.declaredSymbols();
        std::vector<std::string_view> validDesignDeclared;
        validDesignDeclared.reserve(designDeclared.size());
        for (const SymbolId sym : designDeclared)
        {
            if (!sym.valid())
            {
                continue;
            }
            const std::string_view text = design.symbolText(sym);
            if (!text.empty())
            {
                validDesignDeclared.push_back(text);
            }
        }
        w.writePod(static_cast<uint32_t>(validDesignDeclared.size()));
        for (std::string_view text : validDesignDeclared)
        {
            w.writeString(text);
        }

        w.writePod(static_cast<uint32_t>(topGraphs.size()));
        for (const Graph *g : topGraphs)
        {
            w.writeString(g ? std::string_view(g->symbol()) : std::string_view{});
        }

        std::map<std::string, std::string> aliases;
        for (const std::string &graphName : design.graphOrder())
        {
            const Graph *g = design.findGraph(graphName);
            if (!g)
            {
                continue;
            }
            for (const std::string &alias : design.aliasesForGraph(g->symbol()))
            {
                aliases.emplace(alias, g->symbol());
            }
        }
        w.writePod(static_cast<uint32_t>(aliases.size()));
        for (const auto &[alias, target] : aliases)
        {
            w.writeString(alias);
            w.writeString(target);
        }

        // 4. Graphs in design.graphOrder() order
        std::vector<const Graph *> graphs;
        graphs.reserve(design.graphOrder().size());
        for (const std::string &name : design.graphOrder())
        {
            if (const Graph *g = design.findGraph(name))
            {
                graphs.push_back(g);
            }
        }
        w.writePod(static_cast<uint32_t>(graphs.size()));

        for (const Graph *graphPtr : graphs)
        {
            const Graph &graph = *graphPtr;
            w.writeString(graph.symbol());

            const auto declaredSpan = graph.declaredSymbols();
            const auto valuesSpan = graph.values();
            const auto opsSpan = graph.operations();
            const auto inPorts = graph.inputPorts();
            const auto outPorts = graph.outputPorts();
            const auto inoutPorts = graph.inoutPorts();

            // Build dense symbol table in exact LoadJson intern order:
            // (1) declaredSymbols, (2) live values, (3) live ops.
            uint32_t maxSymVal = 0;
            for (const SymbolId sym : declaredSpan)
            {
                if (sym.valid() && sym.value > maxSymVal) maxSymVal = sym.value;
            }
            for (const ValueId v : valuesSpan)
            {
                const SymbolId sym = graph.valueSymbol(v);
                if (sym.valid() && sym.value > maxSymVal) maxSymVal = sym.value;
            }
            for (const OperationId op : opsSpan)
            {
                const SymbolId sym = graph.operationSymbol(op);
                if (sym.valid() && sym.value > maxSymVal) maxSymVal = sym.value;
            }

            std::vector<uint32_t> symToDense(static_cast<std::size_t>(maxSymVal) + 1, UINT32_MAX);
            std::vector<std::string_view> symbolPool;
            symbolPool.reserve(declaredSpan.size() + valuesSpan.size() + opsSpan.size());
            auto internSym = [&](SymbolId sym) -> uint32_t {
                if (!sym.valid() || sym.value >= symToDense.size())
                {
                    throw std::runtime_error("Graph contains invalid symbol while serializing .grhb");
                }
                uint32_t &slot = symToDense[sym.value];
                if (slot == UINT32_MAX)
                {
                    const std::string_view text = graph.symbolText(sym);
                    if (text.empty())
                    {
                        throw std::runtime_error("Graph contains empty symbol while serializing .grhb");
                    }
                    slot = static_cast<uint32_t>(symbolPool.size());
                    symbolPool.push_back(text);
                }
                return slot;
            };

            std::vector<uint32_t> declaredDense;
            declaredDense.reserve(declaredSpan.size());
            for (const SymbolId sym : declaredSpan)
            {
                if (!sym.valid())
                {
                    continue;
                }
                if (graph.symbolText(sym).empty())
                {
                    continue;
                }
                declaredDense.push_back(internSym(sym));
            }

            // Build dense value index map (0..V-1) and value symbol indices
            uint32_t maxValIdx = 0;
            for (const ValueId v : valuesSpan)
            {
                if (v.valid() && v.index > maxValIdx) maxValIdx = v.index;
            }
            std::vector<uint32_t> valToDense(static_cast<std::size_t>(maxValIdx) + 1, UINT32_MAX);
            std::vector<uint32_t> valSymDense(valuesSpan.size());
            for (std::size_t i = 0; i < valuesSpan.size(); ++i)
            {
                const ValueId v = valuesSpan[i];
                valToDense[v.index] = static_cast<uint32_t>(i);
                valSymDense[i] = internSym(graph.valueSymbol(v));
            }

            std::vector<uint32_t> opSymDense(opsSpan.size());
            for (std::size_t i = 0; i < opsSpan.size(); ++i)
            {
                opSymDense[i] = internSym(graph.operationSymbol(opsSpan[i]));
            }

            // Build metaString pool and SrcLoc pool (deque guarantees stable string_view refs)
            std::deque<std::string> metaPool;
            metaPool.emplace_back(); // 0 = ""
            std::unordered_map<std::string_view, uint32_t> metaMap;
            metaMap.reserve(4096);
            metaMap.emplace(std::string_view(metaPool.front()), 0u);
            auto internMetaFast = [&](std::string_view s) -> uint32_t {
                if (s.empty())
                {
                    return 0u;
                }
                if (auto it = metaMap.find(s); it != metaMap.end())
                {
                    return it->second;
                }
                const uint32_t id = static_cast<uint32_t>(metaPool.size());
                metaPool.emplace_back(s);
                metaMap.emplace(std::string_view(metaPool.back()), id);
                return id;
            };

            std::vector<SrcLocKey> srcLocPool;
            srcLocPool.reserve(4096);
            srcLocPool.push_back(SrcLocKey{}); // 0 = nullopt
            std::unordered_map<SrcLocKey, uint32_t, SrcLocKeyHash> srcLocMap;
            srcLocMap.reserve(4096);
            auto internSrcLoc = [&](const std::optional<SrcLoc> &locOpt) -> uint32_t {
                if (!locOpt || isEmptySrcLoc(*locOpt))
                {
                    return 0u;
                }
                SrcLocKey k;
                k.file = internMetaFast(locOpt->file);
                k.line = locOpt->line;
                k.column = locOpt->column;
                k.endLine = locOpt->endLine;
                k.endColumn = locOpt->endColumn;
                k.origin = internMetaFast(locOpt->origin);
                k.pass = internMetaFast(locOpt->pass);
                k.note = internMetaFast(locOpt->note);
                auto [it, inserted] = srcLocMap.try_emplace(k, static_cast<uint32_t>(srcLocPool.size()));
                if (inserted)
                {
                    srcLocPool.push_back(k);
                }
                return it->second;
            };

            // Pre-collect value & op SrcLoc indices and meta strings so pools can be written first
            std::vector<uint32_t> valSrcLocIdx(valuesSpan.size(), 0u);
            for (std::size_t i = 0; i < valuesSpan.size(); ++i)
            {
                valSrcLocIdx[i] = internSrcLoc(graph.valueSrcLoc(valuesSpan[i]));
            }

            std::vector<uint32_t> opSrcLocIdx(opsSpan.size(), 0u);
            for (std::size_t i = 0; i < opsSpan.size(); ++i)
            {
                const OperationId opId = opsSpan[i];
                opSrcLocIdx[i] = internSrcLoc(graph.opSrcLoc(opId));
                for (const auto &attr : graph.opAttrs(opId))
                {
                    internMetaFast(attr.key);
                    if (const auto *s = std::get_if<std::string>(&attr.value))
                    {
                        internMetaFast(*s);
                    }
                    else if (const auto *vs = std::get_if<std::vector<std::string>>(&attr.value))
                    {
                        for (const auto &item : *vs)
                        {
                            internMetaFast(item);
                        }
                    }
                }
            }
            for (const auto &p : inPorts) internMetaFast(p.name);
            for (const auto &p : outPorts) internMetaFast(p.name);
            for (const auto &p : inoutPorts) internMetaFast(p.name);

            // Write pools
            writePackedStringViewPool(w, symbolPool);
            writePackedStringPool(w, metaPool);
            w.writePod(static_cast<uint32_t>(srcLocPool.size()));
            if (!srcLocPool.empty())
            {
                w.writeBytes(srcLocPool.data(), srcLocPool.size() * sizeof(SrcLocKey));
            }

            // Write declared symbols
            w.writePod(static_cast<uint32_t>(declaredDense.size()));
            if (!declaredDense.empty())
            {
                w.writeBytes(declaredDense.data(), declaredDense.size() * sizeof(uint32_t));
            }

            // Write values
            w.writePod(static_cast<uint32_t>(valuesSpan.size()));
            for (std::size_t i = 0; i < valuesSpan.size(); ++i)
            {
                const ValueId v = valuesSpan[i];
                w.writePod(valSymDense[i]);
                w.writePod(graph.valueWidth(v));
                const uint8_t flags = static_cast<uint8_t>((graph.valueSigned(v) ? 1u : 0u) |
                                                           (static_cast<uint32_t>(graph.valueType(v)) << 1));
                w.writePod(flags);
                w.writePod(valSrcLocIdx[i]);
            }

            // Write ports
            auto mapVal = [&](ValueId v) -> uint32_t {
                if (!v.valid() || v.index >= valToDense.size() || valToDense[v.index] == UINT32_MAX)
                {
                    throw std::runtime_error("Unmapped ValueId while serializing .grhb");
                }
                return valToDense[v.index];
            };
            w.writePod(static_cast<uint32_t>(inPorts.size()));
            for (const auto &p : inPorts)
            {
                w.writePod(internMetaFast(p.name));
                w.writePod(mapVal(p.value));
            }
            w.writePod(static_cast<uint32_t>(outPorts.size()));
            for (const auto &p : outPorts)
            {
                w.writePod(internMetaFast(p.name));
                w.writePod(mapVal(p.value));
            }
            w.writePod(static_cast<uint32_t>(inoutPorts.size()));
            for (const auto &p : inoutPorts)
            {
                w.writePod(internMetaFast(p.name));
                w.writePod(mapVal(p.in));
                w.writePod(mapVal(p.out));
                w.writePod(mapVal(p.oe));
            }

            // Write operations
            w.writePod(static_cast<uint32_t>(opsSpan.size()));
            for (std::size_t i = 0; i < opsSpan.size(); ++i)
            {
                const OperationId opId = opsSpan[i];
                w.writePod(opSymDense[i]);
                w.writePod(static_cast<uint16_t>(graph.opKind(opId)));
                w.writePod(opSrcLocIdx[i]);

                const auto operands = graph.opOperands(opId);
                w.writePod(static_cast<uint32_t>(operands.size()));
                for (const ValueId v : operands)
                {
                    w.writePod(mapVal(v));
                }

                const auto results = graph.opResults(opId);
                w.writePod(static_cast<uint32_t>(results.size()));
                for (const ValueId v : results)
                {
                    w.writePod(mapVal(v));
                }

                const auto attrs = graph.opAttrs(opId);
                w.writePod(static_cast<uint32_t>(attrs.size()));
                for (const auto &attr : attrs)
                {
                    w.writePod(internMetaFast(attr.key));
                    const uint8_t tag = static_cast<uint8_t>(attr.value.index());
                    w.writePod(tag);
                    switch (tag)
                    {
                    case 0: // bool
                        w.writePod(static_cast<uint8_t>(std::get<bool>(attr.value) ? 1u : 0u));
                        break;
                    case 1: // int64_t
                        w.writePod(std::get<int64_t>(attr.value));
                        break;
                    case 2: // double
                    {
                        const double dv = std::get<double>(attr.value);
                        if (!std::isfinite(dv))
                        {
                            throw std::runtime_error("Non-finite double attribute cannot be serialized");
                        }
                        w.writePod(dv);
                        break;
                    }
                    case 3: // string
                        w.writePod(internMetaFast(std::get<std::string>(attr.value)));
                        break;
                    case 4: // vector<bool>
                    {
                        const auto &vb = std::get<std::vector<bool>>(attr.value);
                        const uint32_t n = static_cast<uint32_t>(vb.size());
                        w.writePod(n);
                        const std::size_t nBytes = (vb.size() + 7u) / 8u;
                        std::vector<uint8_t> packed(nBytes, 0u);
                        for (std::size_t b = 0; b < vb.size(); ++b)
                        {
                            if (vb[b])
                            {
                                packed[b >> 3] |= static_cast<uint8_t>(1u << (b & 7u));
                            }
                        }
                        w.writeBytes(packed.data(), packed.size());
                        break;
                    }
                    case 5: // vector<int64_t>
                    {
                        const auto &vi = std::get<std::vector<int64_t>>(attr.value);
                        w.writePod(static_cast<uint32_t>(vi.size()));
                        if (!vi.empty())
                        {
                            w.writeBytes(vi.data(), vi.size() * sizeof(int64_t));
                        }
                        break;
                    }
                    case 6: // vector<double>
                    {
                        const auto &vd = std::get<std::vector<double>>(attr.value);
                        for (double dv : vd)
                        {
                            if (!std::isfinite(dv))
                            {
                                throw std::runtime_error("Non-finite double in vector attribute cannot be serialized");
                            }
                        }
                        w.writePod(static_cast<uint32_t>(vd.size()));
                        if (!vd.empty())
                        {
                            w.writeBytes(vd.data(), vd.size() * sizeof(double));
                        }
                        break;
                    }
                    case 7: // vector<string>
                    {
                        const auto &vs = std::get<std::vector<std::string>>(attr.value);
                        w.writePod(static_cast<uint32_t>(vs.size()));
                        for (const auto &item : vs)
                        {
                            w.writePod(internMetaFast(item));
                        }
                        break;
                    }
                    default:
                        throw std::runtime_error("Unknown AttributeValue variant index");
                    }
                }
            }
        }

        w.writeBytes(kFooter, sizeof(kFooter));
        return w.take();
    }

    wolvrix::lib::grh::Design deserializeDesignBinary(std::string_view data)
    {
        using namespace wolvrix::lib::grh;

        BinReader r(data);
        char magic[sizeof(kMagic)]{};
        r.readBytes(magic, sizeof(magic));
        if (std::memcmp(magic, kMagic, sizeof(kMagic)) != 0)
        {
            throw std::runtime_error("Invalid binary GRH (.grhb) magic header");
        }
        const uint32_t version = r.readPod<uint32_t>();
        if (version != kFormatVersion)
        {
            throw std::runtime_error("Unsupported binary GRH (.grhb) version: " + std::to_string(version));
        }
        const uint32_t flags = r.readPod<uint32_t>();
        if (flags != 0u)
        {
            throw std::runtime_error("Unsupported binary GRH (.grhb) flags: " + std::to_string(flags));
        }

        // Read enum tables
        const uint32_t numOpKinds = r.readPod<uint32_t>();
        std::vector<OperationKind> opKindTable(numOpKinds);
        for (uint32_t i = 0; i < numOpKinds; ++i)
        {
            const std::string_view name = r.readStringView();
            const auto parsed = parseOperationKind(name);
            if (!parsed)
            {
                throw std::runtime_error("Unknown OperationKind in binary GRH: " + std::string(name));
            }
            opKindTable[i] = *parsed;
        }
        const uint32_t numValueTypes = r.readPod<uint32_t>();
        std::vector<ValueType> valueTypeTable(numValueTypes);
        for (uint32_t i = 0; i < numValueTypes; ++i)
        {
            const std::string_view name = r.readStringView();
            const auto parsed = parseValueType(name);
            if (!parsed)
            {
                throw std::runtime_error("Unknown ValueType in binary GRH: " + std::string(name));
            }
            valueTypeTable[i] = *parsed;
        }

        Design design;

        // Design declaredSymbols
        const uint32_t designDeclaredCount = r.readPod<uint32_t>();
        for (uint32_t i = 0; i < designDeclaredCount; ++i)
        {
            const std::string_view name = r.readStringView();
            if (!name.empty())
            {
                design.addDeclaredSymbol(design.internSymbol(name));
            }
        }

        // Tops & aliases (applied after graphs are created)
        const uint32_t topCount = r.readPod<uint32_t>();
        std::vector<std::string_view> tops;
        tops.reserve(topCount);
        for (uint32_t i = 0; i < topCount; ++i)
        {
            tops.push_back(r.readStringView());
        }

        const uint32_t aliasCount = r.readPod<uint32_t>();
        std::vector<std::pair<std::string_view, std::string_view>> aliases;
        aliases.reserve(aliasCount);
        for (uint32_t i = 0; i < aliasCount; ++i)
        {
            const std::string_view a = r.readStringView();
            const std::string_view t = r.readStringView();
            aliases.emplace_back(a, t);
        }

        // Graphs
        const uint32_t graphCount = r.readPod<uint32_t>();
        for (uint32_t gi = 0; gi < graphCount; ++gi)
        {
            const std::string_view graphName = r.readStringView();
            Graph &graph = design.createGraph(std::string(graphName));

            const auto symbolPool = readPackedStringPool(r);
            const auto metaPool = readPackedStringPool(r);
            const uint32_t srcLocCount = r.readPod<uint32_t>();
            std::vector<SrcLocKey> srcLocKeys(srcLocCount);
            if (srcLocCount > 0)
            {
                r.readBytes(srcLocKeys.data(), static_cast<std::size_t>(srcLocCount) * sizeof(SrcLocKey));
            }
            auto getMeta = [&](uint32_t idx) -> std::string_view {
                if (idx >= metaPool.size())
                {
                    throw std::runtime_error("Meta string index out of range in binary GRH");
                }
                return metaPool[idx];
            };
            std::vector<SrcLoc> srcLocs(srcLocCount);
            for (uint32_t i = 1; i < srcLocCount; ++i)
            {
                const auto &k = srcLocKeys[i];
                srcLocs[i] = SrcLoc{
                    std::string(getMeta(k.file)),
                    k.line,
                    k.column,
                    k.endLine,
                    k.endColumn,
                    std::string(getMeta(k.origin)),
                    std::string(getMeta(k.pass)),
                    std::string(getMeta(k.note))};
            }

            // Intern symbols in exact stored order (matching LoadJson SymbolId numbering)
            graph.reserveSymbolCapacity(symbolPool.size());
            std::vector<SymbolId> symIds(symbolPool.size());
            for (std::size_t i = 0; i < symbolPool.size(); ++i)
            {
                symIds[i] = graph.internSymbol(symbolPool[i]);
            }
            auto getSym = [&](uint32_t idx) -> SymbolId {
                if (idx >= symIds.size())
                {
                    throw std::runtime_error("Symbol index out of range in binary GRH");
                }
                return symIds[idx];
            };

            // Declared symbols
            const uint32_t declaredCount = r.readPod<uint32_t>();
            graph.reserveDeclaredSymbolCapacity(declaredCount);
            std::vector<uint32_t> declaredIdx(declaredCount);
            if (declaredCount > 0)
            {
                r.readBytes(declaredIdx.data(), static_cast<std::size_t>(declaredCount) * sizeof(uint32_t));
            }
            for (uint32_t idx : declaredIdx)
            {
                graph.addDeclaredSymbol(getSym(idx));
            }

            // Values
            const uint32_t valCount = r.readPod<uint32_t>();
            graph.reserveValueCapacity(valCount);
            std::vector<ValueId> valIds(valCount);
            for (uint32_t i = 0; i < valCount; ++i)
            {
                const uint32_t symIdx = r.readPod<uint32_t>();
                const int32_t width = r.readPod<int32_t>();
                const uint8_t vFlags = r.readPod<uint8_t>();
                const uint32_t locIdx = r.readPod<uint32_t>();
                const bool isSigned = (vFlags & 1u) != 0u;
                const uint32_t vtIdx = static_cast<uint32_t>(vFlags >> 1);
                if (vtIdx >= valueTypeTable.size())
                {
                    throw std::runtime_error("ValueType index out of range in binary GRH");
                }
                const ValueId v = graph.createValue(getSym(symIdx), width, isSigned, valueTypeTable[vtIdx]);
                if (locIdx >= srcLocs.size())
                {
                    throw std::runtime_error("Value SrcLoc index out of range in binary GRH");
                }
                if (locIdx != 0u)
                {
                    graph.setValueSrcLoc(v, srcLocs[locIdx]);
                }
                valIds[i] = v;
            }
            auto getVal = [&](uint32_t idx) -> ValueId {
                if (idx >= valIds.size())
                {
                    throw std::runtime_error("Value index out of range in binary GRH");
                }
                return valIds[idx];
            };

            // Ports
            const uint32_t inPortCount = r.readPod<uint32_t>();
            for (uint32_t i = 0; i < inPortCount; ++i)
            {
                const uint32_t nameIdx = r.readPod<uint32_t>();
                const uint32_t vIdx = r.readPod<uint32_t>();
                graph.bindInputPort(getMeta(nameIdx), getVal(vIdx));
            }
            const uint32_t outPortCount = r.readPod<uint32_t>();
            for (uint32_t i = 0; i < outPortCount; ++i)
            {
                const uint32_t nameIdx = r.readPod<uint32_t>();
                const uint32_t vIdx = r.readPod<uint32_t>();
                graph.bindOutputPort(getMeta(nameIdx), getVal(vIdx));
            }
            const uint32_t inoutPortCount = r.readPod<uint32_t>();
            for (uint32_t i = 0; i < inoutPortCount; ++i)
            {
                const uint32_t nameIdx = r.readPod<uint32_t>();
                const uint32_t inIdx = r.readPod<uint32_t>();
                const uint32_t outIdx = r.readPod<uint32_t>();
                const uint32_t oeIdx = r.readPod<uint32_t>();
                graph.bindInoutPort(getMeta(nameIdx), getVal(inIdx), getVal(outIdx), getVal(oeIdx));
            }

            // Operations
            const uint32_t opCount = r.readPod<uint32_t>();
            graph.reserveOperationCapacity(opCount);
            std::vector<uint32_t> tmpIdx;
            for (uint32_t i = 0; i < opCount; ++i)
            {
                const uint32_t symIdx = r.readPod<uint32_t>();
                const uint16_t kindIdx = r.readPod<uint16_t>();
                const uint32_t locIdx = r.readPod<uint32_t>();
                if (kindIdx >= opKindTable.size())
                {
                    throw std::runtime_error("OperationKind index out of range in binary GRH");
                }
                if (locIdx >= srcLocs.size())
                {
                    throw std::runtime_error("Operation SrcLoc index out of range in binary GRH");
                }
                const OperationId opId = graph.createOperation(opKindTable[kindIdx], getSym(symIdx));

                const uint32_t operandCount = r.readPod<uint32_t>();
                if (operandCount > 0)
                {
                    tmpIdx.resize(operandCount);
                    r.readBytes(tmpIdx.data(), static_cast<std::size_t>(operandCount) * sizeof(uint32_t));
                    graph.reserveOpOperandCapacity(opId, operandCount);
                    for (uint32_t vIdx : tmpIdx)
                    {
                        graph.addOperand(opId, getVal(vIdx));
                    }
                }

                const uint32_t resultCount = r.readPod<uint32_t>();
                if (resultCount > 0)
                {
                    tmpIdx.resize(resultCount);
                    r.readBytes(tmpIdx.data(), static_cast<std::size_t>(resultCount) * sizeof(uint32_t));
                    graph.reserveOpResultCapacity(opId, resultCount);
                    for (uint32_t vIdx : tmpIdx)
                    {
                        graph.addResult(opId, getVal(vIdx));
                    }
                }

                // Set op SrcLoc AFTER addResult so addResult does not copy op.srcLoc onto values with nullopt srcLoc
                if (locIdx != 0u)
                {
                    graph.setOpSrcLoc(opId, srcLocs[locIdx]);
                }

                const uint32_t attrCount = r.readPod<uint32_t>();
                if (attrCount > 0)
                {
                    graph.reserveOpAttrCapacity(opId, attrCount);
                }
                for (uint32_t ai = 0; ai < attrCount; ++ai)
                {
                    const std::string_view key = getMeta(r.readPod<uint32_t>());
                    const uint8_t tag = r.readPod<uint8_t>();
                    switch (tag)
                    {
                    case 0:
                        graph.setAttr(opId, key, r.readPod<uint8_t>() != 0u);
                        break;
                    case 1:
                        graph.setAttr(opId, key, r.readPod<int64_t>());
                        break;
                    case 2:
                    {
                        const double dv = r.readPod<double>();
                        if (!std::isfinite(dv))
                        {
                            throw std::runtime_error("Non-finite double attribute in binary GRH");
                        }
                        graph.setAttr(opId, key, dv);
                        break;
                    }
                    case 3:
                        graph.setAttr(opId, key, std::string(getMeta(r.readPod<uint32_t>())));
                        break;
                    case 4:
                    {
                        const uint32_t n = r.readPod<uint32_t>();
                        const std::size_t nBytes = (static_cast<std::size_t>(n) + 7u) / 8u;
                        const std::string_view packed = r.readRawSlice(nBytes);
                        std::vector<bool> vb(n, false);
                        for (uint32_t b = 0; b < n; ++b)
                        {
                            if ((static_cast<uint8_t>(packed[b >> 3]) >> (b & 7u)) & 1u)
                            {
                                vb[b] = true;
                            }
                        }
                        graph.setAttr(opId, key, std::move(vb));
                        break;
                    }
                    case 5:
                    {
                        const uint32_t n = r.readPod<uint32_t>();
                        std::vector<int64_t> vi(n);
                        if (n > 0)
                        {
                            r.readBytes(vi.data(), static_cast<std::size_t>(n) * sizeof(int64_t));
                        }
                        graph.setAttr(opId, key, std::move(vi));
                        break;
                    }
                    case 6:
                    {
                        const uint32_t n = r.readPod<uint32_t>();
                        std::vector<double> vd(n);
                        if (n > 0)
                        {
                            r.readBytes(vd.data(), static_cast<std::size_t>(n) * sizeof(double));
                        }
                        for (double dv : vd)
                        {
                            if (!std::isfinite(dv))
                            {
                                throw std::runtime_error("Non-finite double vector attribute in binary GRH");
                            }
                        }
                        graph.setAttr(opId, key, std::move(vd));
                        break;
                    }
                    case 7:
                    {
                        const uint32_t n = r.readPod<uint32_t>();
                        std::vector<std::string> vs;
                        vs.reserve(n);
                        for (uint32_t s = 0; s < n; ++s)
                        {
                            vs.emplace_back(getMeta(r.readPod<uint32_t>()));
                        }
                        graph.setAttr(opId, key, std::move(vs));
                        break;
                    }
                    default:
                        throw std::runtime_error("Unknown attribute tag in binary GRH: " + std::to_string(tag));
                    }
                }
            }
        }

        // Apply aliases & tops
        for (const auto &[alias, target] : aliases)
        {
            Graph *g = design.findGraph(target);
            if (!g)
            {
                throw std::runtime_error("Alias target graph not found in binary GRH: " + std::string(target));
            }
            design.registerGraphAlias(std::string(alias), *g);
        }
        for (std::string_view topName : tops)
        {
            design.markAsTop(topName);
        }

        char footer[sizeof(kFooter)]{};
        r.readBytes(footer, sizeof(footer));
        if (std::memcmp(footer, kFooter, sizeof(kFooter)) != 0 || r.pos() != r.size())
        {
            throw std::runtime_error("Corrupt or trailing bytes in binary GRH (.grhb)");
        }

        return design;
    }

} // namespace wolvrix::lib::store
