#include "annotations.hpp"
#include "dialect/grh/ops.hpp"

#include <algorithm>
#include <cctype>
#include <set>

namespace wolvrix::lib::ingest::firrtl::detail {
namespace {
// XSAI's PrintControl has already transformed the circuit before serialization.
constexpr std::string_view disableAllPrint = "xiangshan.transforms.DisableAllPrintAnnotation";
constexpr std::string_view removeAssert = "xiangshan.transforms.RemoveAssertAnnotation";

// The lexer validates JSON. Interpret one annotation at a time without a
// generic tree for the large circuit-level payload.
class Reader {
public:
    explicit Reader(std::string_view text) : text_(text) {}
    explicit Reader(const Source& source)
        : text_(source.annotations()), circuit_(source.circuit()), chisel6_(source.version() == "3.3.0") {
        base_ = static_cast<uint64_t>(text_.data() - source.text().data());
        for (uint64_t i = 0; i < base_; ++i) {
            if (source.text()[i] == '\n') { ++line_; column_ = 1; } else ++column_;
        }
    }
    AnnotationIndex parse() {
        AnnotationIndex result; expect('[');
        if (accept(']')) return result;
        do {
            Annotation record; space(); const auto begin = cursor_; record.range = range(); expect('{');
            if (!accept('}')) {
                do {
                    auto key = string(); expect(':');
                    auto value = chisel6_ ? chiselField(key) : string();
                    if (!record.fields.emplace(std::move(key), std::move(value)).second) fail("duplicate annotation field");
                } while (accept(','));
                expect('}');
            }
            record.raw = std::string(text_.substr(begin, cursor_ - begin));
            record.range.end = base_ + cursor_;
            if (!record.fields.contains("class")) fail("annotation requires class and target");
            record.kind = record.fields.at("class");
            if (chisel6_ && (record.kind == "chisel3.experimental.EnumAnnotations$EnumDefAnnotation" ||
                             record.kind == disableAllPrint || record.kind == removeAssert)) {
                record.target = "~" + std::string(circuit_) + "|" + std::string(circuit_);
            } else {
                if (!record.fields.contains("target")) fail("annotation requires class and target");
                record.target = record.fields.at("target");
                if (chisel6_ && !record.target.starts_with('~')) normalizeNamedTarget(record.target);
            }
            const auto separator = record.target.find('|');
            if (record.target.empty() || record.target.front() != '~' || separator == std::string::npos ||
                record.target.find('|', separator + 1) != std::string::npos) fail("unsupported annotation target");
            const auto end = record.target.find_first_of("/>", separator + 1);
            record.module = record.target.substr(separator + 1, end - separator - 1);
            if (record.module.empty()) fail("annotation target requires a module");
            ++result.counts[record.kind];
            result.byModule[record.module].push_back(result.records.size());
            result.records.push_back(std::move(record));
        } while (accept(','));
        expect(']'); space(); if (cursor_ != text_.size()) fail("trailing annotation content");
        return result;
    }
private:
    std::string_view text_;
    std::string_view circuit_;
    bool chisel6_ = false;
    std::size_t cursor_ = 0;
    std::size_t located_ = 0;
    uint64_t base_ = 0, line_ = 1, column_ = 1;
    Range range() {
        while (located_ < cursor_) {
            if (text_[located_++] == '\n') { ++line_; column_ = 1; } else ++column_;
        }
        return {base_ + cursor_, base_ + cursor_, line_, column_, {}};
    }
    [[noreturn]] void fail(const char* message) { throw Error(range(), message); }
    void space() { while (cursor_ < text_.size() && std::isspace(static_cast<unsigned char>(text_[cursor_]))) ++cursor_; }
    bool accept(char c) { space(); if (cursor_ == text_.size() || text_[cursor_] != c) return false; ++cursor_; return true; }
    void expect(char c) { if (!accept(c)) fail("unsupported annotation JSON schema"); }
    void normalizeNamedTarget(std::string& target) {
        const auto separator = target.find('.');
        if (separator == std::string::npos || separator == 0 || target.ends_with('.') ||
            target.find("..") != std::string::npos || target.find_first_of("~|>/") != std::string::npos) {
            fail("unsupported annotation target");
        }
        target[separator] = '|';
        const auto component = target.find('.', separator + 1);
        if (component != std::string::npos) target[component] = '>';
        target.insert(target.begin(), '~');
    }
    std::string chiselField(std::string_view key) {
        space();
        const auto begin = cursor_;
        if (key == "definition") {
            expect('{');
            std::set<std::string> names;
            if (!accept('}')) {
                do {
                    if (!names.insert(string()).second) fail("duplicate enum definition name");
                    expect(':');
                    space();
                    const auto digits = cursor_;
                    while (cursor_ < text_.size() && text_[cursor_] >= '0' && text_[cursor_] <= '9') ++cursor_;
                    if (cursor_ == digits) fail("expected unsigned enum value");
                } while (accept(','));
                expect('}');
            }
        } else if (key == "fields") {
            expect('[');
            if (!accept(']')) {
                do {
                    expect('[');
                    if (!accept(']')) {
                        do { string(); } while (accept(','));
                        expect(']');
                    }
                } while (accept(','));
                expect(']');
            }
        } else if (key == "inclusive") {
            if (text_.substr(cursor_, 4) == "true") cursor_ += 4;
            else if (text_.substr(cursor_, 5) == "false") cursor_ += 5;
            else fail("expected boolean inclusive flag");
        } else {
            return string();
        }
        return std::string(text_.substr(begin, cursor_ - begin));
    }
    uint32_t hex4() {
        uint32_t result = 0;
        for (int i = 0; i < 4; ++i) {
            if (cursor_ == text_.size()) fail("truncated annotation Unicode escape");
            const auto c = text_[cursor_++]; unsigned digit;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            else fail("invalid annotation Unicode escape");
            result = result * 16 + digit;
        }
        return result;
    }
    std::string string() {
        expect('"'); std::string result;
        while (cursor_ < text_.size()) {
            auto c = text_[cursor_++];
            if (c == '"') return result;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in annotation string");
            if (c != '\\') { result += c; continue; }
            if (cursor_ == text_.size()) fail("truncated annotation string");
            c = text_[cursor_++];
            switch (c) {
            case '"': case '\\': case '/': result += c; break;
            case 'b': result += '\b'; break; case 'f': result += '\f'; break;
            case 'n': result += '\n'; break; case 'r': result += '\r'; break; case 't': result += '\t'; break;
            case 'u': {
                auto point = hex4();
                if (point >= 0xd800 && point <= 0xdbff) {
                    if (cursor_ + 2 > text_.size() || text_[cursor_++] != '\\' || text_[cursor_++] != 'u') fail("missing annotation low surrogate");
                    const auto low = hex4(); if (low < 0xdc00 || low > 0xdfff) fail("invalid annotation low surrogate");
                    point = 0x10000 + ((point - 0xd800) << 10) + low - 0xdc00;
                } else if (point >= 0xdc00 && point <= 0xdfff) fail("unpaired annotation low surrogate");
                if (point < 0x80) result += static_cast<char>(point);
                else {
                    if (point < 0x800) result += static_cast<char>(0xc0 | (point >> 6));
                    else {
                        if (point < 0x10000) result += static_cast<char>(0xe0 | (point >> 12));
                        else { result += static_cast<char>(0xf0 | (point >> 18)); result += static_cast<char>(0x80 | ((point >> 12) & 63)); }
                        result += static_cast<char>(0x80 | ((point >> 6) & 63));
                    }
                    result += static_cast<char>(0x80 | (point & 63));
                }
                break;
            }
            default: fail("invalid annotation escape");
            }
        }
        fail("unterminated annotation string");
    }
};
}

AnnotationIndex readAnnotations(const Source& source) {
    if (source.annotations().empty()) return {};
    auto result = Reader(source).parse();
    validateAnnotations(source, result, true);
    return result;
}
AnnotationIndex parseAnnotations(std::string_view text) { return Reader(text).parse(); }
bool isFullResetAnnotation(std::string_view kind) noexcept {
    return kind == "circt.FullResetAnnotation" ||
           kind == "sifive.enterprise.firrtl.FullAsyncResetAnnotation";
}

bool isExcludeFullResetAnnotation(std::string_view kind) noexcept {
    return kind == "circt.ExcludeFromFullResetAnnotation" ||
           kind == "sifive.enterprise.firrtl.IgnoreFullAsyncResetAnnotation";
}

namespace {
const Type& resolveSourceAlias(const Source& source, TypeId id, Range range) {
    std::set<std::string_view> seen;
    while (source.arena().types.at(id).kind == TypeKind::Alias) {
        const auto name = source.arena().types.at(id).name;
        if (!seen.insert(name).second) throw Error(range, "cyclic FIRRTL type alias in annotation target");
        const auto alias = std::find_if(source.aliases().begin(), source.aliases().end(),
                                        [&](const auto& item) { return item.name == name; });
        if (alias == source.aliases().end()) throw Error(range, "unknown FIRRTL type alias in annotation target");
        id = alias->type;
    }
    return source.arena().types.at(id);
}

void validateExcludeTargetPath(const Source& source, const Annotation& record) {
    if (record.target.find('>') != std::string::npos)
        throw Error(record.range, "ExcludeFromFullResetAnnotation requires a module or instance target");
    const auto sep = record.target.find('|');
    const auto slash = record.target.find('/', sep + 1);
    if (slash == std::string::npos) return;
    std::size_t pos = slash;
    while (pos != std::string::npos) {
        const auto next = record.target.find('/', pos + 1);
        const auto hop = std::string_view(record.target).substr(pos + 1, next == std::string::npos ? std::string_view::npos : next - pos - 1);
        const auto colon = hop.find(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 == hop.size() ||
            hop.find(':', colon + 1) != std::string_view::npos)
            throw Error(record.range, "malformed ExcludeFromFullResetAnnotation instance target");
        const auto mod = hop.substr(colon + 1);
        if (!source.findModule(mod))
            throw Error(record.range, "annotation targets an unknown module '" + std::string(mod) + "'");
        pos = next;
    }
}
} // namespace

void validateAnnotations(const Source& source, const AnnotationIndex& result, bool embedded) {
    std::map<std::string, std::vector<std::string>> schemas{
        {"firrtl.transforms.DedupGroupAnnotation", {"class", "target", "group"}},
        {"firrtl.transforms.NoDedupAnnotation", {"class", "target"}},
        {"circt.FullResetAnnotation", {"class", "target", "resetType"}},
        {"sifive.enterprise.firrtl.FullAsyncResetAnnotation", {"class", "target"}},
        {"circt.ExcludeFromFullResetAnnotation", {"class", "target"}},
        {"sifive.enterprise.firrtl.IgnoreFullAsyncResetAnnotation", {"class", "target"}},
        {"firrtl.transforms.DontTouchAnnotation", {"class", "target"}},
        {"firrtl.passes.InlineAnnotation", {"class", "target"}},
        {"chisel3.util.experimental.decode.DecodeTableAnnotation", {"class", "target", "truthTable", "minimizedTable"}},
        {"firrtl.transforms.BlackBoxInlineAnno", {"class", "target", "name", "text"}},
        {"firrtl.transforms.BlackBoxPathAnno", {"class", "target", "path"}},
        {"firrtl.transforms.BlackBoxResourceAnno", {"class", "target", "resourceId"}}
    };
    if (embedded) {
        schemas["firrtl.passes.wiring.SourceAnnotation"] = {"class", "target", "pin"};
        schemas["firrtl.passes.wiring.SinkAnnotation"] = {"class", "target", "pin"};
    }
    if (embedded && source.version() == "3.3.0") {
        schemas[std::string(disableAllPrint)] = {"class"};
        schemas[std::string(removeAssert)] = {"class"};
        schemas["chisel3.experimental.EnumAnnotations$EnumDefAnnotation"] = {"class", "typeName", "definition"};
        schemas["chisel3.experimental.EnumAnnotations$EnumComponentAnnotation"] = {"class", "target", "enumTypeName"};
        schemas["chisel3.experimental.EnumAnnotations$EnumVecAnnotation"] = {"class", "target", "typeName", "fields"};
        schemas["sifive.enterprise.firrtl.NestedPrefixModulesAnnotation"] = {"class", "target", "prefix", "inclusive"};
    }
    for (const auto& record : result.records) {
        const auto schema = schemas.find(record.kind);
        if (schema == schemas.end()) throw Error(record.range, "unsupported FIRRTL annotation class '" + record.kind + "'");
        if (record.fields.size() != schema->second.size() || std::any_of(schema->second.begin(), schema->second.end(), [&](const auto& key) { return !record.fields.contains(key); }))
            throw Error(record.range, "unsupported annotation fields for '" + record.kind + "'");
        const auto module = source.findModule(record.module);
        if (!module) throw Error(record.range, "annotation targets an unknown module '" + record.module + "'");
        const auto circuit = record.target.substr(1, record.target.find('|') - 1);
        if (!circuit.empty() && circuit != source.circuit()) throw Error(record.range, "annotation targets another circuit");
        if (record.kind.starts_with("firrtl.transforms.BlackBox") && source.modules()[*module].kind != ModuleKind::External)
            throw Error(record.range, "blackbox source annotation requires an external module");
        const auto component = record.target.find('>');
        if (isFullResetAnnotation(record.kind)) {
            const auto& target = source.modules()[*module];
            const bool async = record.kind == "sifive.enterprise.firrtl.FullAsyncResetAnnotation" ||
                               record.fields.at("resetType") == "async";
            const bool sync = record.kind == "circt.FullResetAnnotation" &&
                              record.fields.at("resetType") == "sync";
            if (!async && !sync)
                throw Error(record.range, "FullResetAnnotation requires resetType 'sync' or 'async'");
            if (target.kind != ModuleKind::Module || component == std::string::npos ||
                record.target.find('/') != std::string::npos)
                throw Error(record.range, "FullResetAnnotation requires a local port, wire or node target");
            const auto name = record.target.substr(component + 1);
            if (name.empty() || name.find_first_of(".[]>") != std::string::npos)
                throw Error(record.range, "FullResetAnnotation target must be a ground port, wire or node");
            const auto port = std::find_if(target.ports.begin(), target.ports.end(),
                [&](const Port& candidate) { return candidate.name == name; });
            if (port != target.ports.end()) {
                const auto& type = resolveSourceAlias(source, port->type, record.range);
                if (async) {
                    if (type.kind != TypeKind::Reset && type.kind != TypeKind::AsyncReset)
                        throw Error(record.range, "FullResetAnnotation with resetType 'async' requires Reset or AsyncReset");
                } else {
                    if (type.kind != TypeKind::Reset && (type.kind != TypeKind::UInt || type.width == 0 || type.width > 1))
                        throw Error(record.range, "FullResetAnnotation with resetType 'sync' requires Reset or one-bit UInt");
                }
            }
        }
        if (isExcludeFullResetAnnotation(record.kind)) validateExcludeTargetPath(source, record);
        if (record.kind == "firrtl.transforms.NoDedupAnnotation" && record.target.find_first_of(">/") != std::string::npos)
            throw Error(record.range, "NoDedupAnnotation requires a module target");
        if (component != std::string::npos && (component + 1 == record.target.size() || record.target.find('>', component + 1) != std::string::npos))
            throw Error(record.range, "malformed annotation component target");
    }
}
std::span<const std::size_t> moduleAnnotations(const Source& source, std::string_view module,
                                               const AnnotationIndex& annotations) {
    const auto& origins = Access::get(source).choiceOrigins;
    const auto origin = origins.find(module);
    const auto grouped = annotations.byModule.find(std::string(origin == origins.end() ? module : origin->second));
    if (grouped == annotations.byModule.end()) return {};
    return grouped->second;
}

void applyAnnotations(const Source& source, const Module& module, const AnnotationIndex& annotations, core::Graph& graph) {
    std::vector<std::string> counts, records;
    for (const auto& [kind, count] : annotations.counts) counts.push_back(kind + "=" + std::to_string(count));
    std::vector<const Annotation*> targets;
    for (const auto index : moduleAnnotations(source, module.name, annotations)) {
        const auto& record = annotations.records[index];
        records.emplace_back(record.raw);
        if (record.kind == "firrtl.transforms.DontTouchAnnotation" && record.target.find('>') != std::string::npos)
            targets.push_back(&record);
    }
    std::map<std::string_view, std::vector<core::SymbolId>, std::less<>> anchors;
    if (!targets.empty()) {
        for (const auto value : graph.values()) {
            const auto symbol = graph.valueSymbol(value);
            anchors[graph.symbolText(symbol)].push_back(symbol);
        }
        for (const auto op : graph.operations()) {
            if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerDecl) continue;
            const auto symbol = graph.operationSymbol(op);
            anchors[graph.symbolText(symbol)].push_back(symbol);
            for (const auto& attribute : graph.opAttrRange(op)) {
                if (attribute.key() != "firrtl.memory") continue;
                if (const auto name = attribute.value().get<std::string>()) anchors[*name].push_back(symbol);
            }
        }
    }
    // Empty anchor entries resolve erased zero-width leaves without inventing
    // executable carriers. Keep their owning metadata copy alive with the index.
    const auto elided = targets.empty() ? std::nullopt : graph.metadata("firrtl.elidedLeaves");
    if (elided)
        for (const auto& name : std::get<std::vector<std::string>>(*elided)) anchors.try_emplace(name);
    for (const auto* target : targets) {
        const auto& record = *target;
        const auto at = record.target.find('>');
        if (record.target.find('/') < at) throw Error(module.range, "hierarchical DontTouch target requires F07");
        std::string symbol = record.target.substr(at + 1);
        const auto index = symbol.find('['); if (index != std::string::npos) symbol.resize(index);
        for (auto dot = symbol.find('.'); dot != std::string::npos; dot = symbol.find('.', dot + 7)) symbol.replace(dot, 1, "__DOT__");
        bool found = false;
        const auto anchor = [&](const auto& entry) {
            for (const auto symbol : entry.second) graph.addDeclaredSymbol(symbol);
            found = true;
        };
        if (const auto exact = anchors.find(symbol); exact != anchors.end()) anchor(*exact);
        const auto prefix = symbol + "__DOT__";
        for (auto field = anchors.lower_bound(prefix); field != anchors.end() && field->first.starts_with(prefix); ++field) {
            anchor(*field);
        }
        if (!found) throw Error(module.range, "DontTouch target cannot be resolved: " + record.target);
    }
    graph.setMetadata("firrtl.annotationCounts", counts);
    graph.setMetadata("firrtl.annotations", records);
}
} // namespace wolvrix::lib::ingest::firrtl::detail
