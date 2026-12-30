#include "ingest/firrtl.hpp"
#include "firrtl/semantic.hpp"
#include "firrtl/annotations.hpp"
#include "firrtl/incremental.hpp"
#include "mixed.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <future>
#include <iostream>
#include <limits>
#include <numeric>
#include <thread>
#include <unordered_set>

namespace wolvrix::lib::ingest {
namespace {

// Native stage timing is deliberately runtime-disabled.  The benchmark
// driver can enable it with WOLVRIX_FIRRTL_INGEST_PROFILE=1 without changing
// the normal ingest path or its output.  CPU time is process-wide, so nested
// and overlapping timers are diagnostic intervals and must not be summed.
bool stageProfileEnabled() noexcept {
    if (core::GenerationScope::current()) return core::generationFlag("ingest-profile");
    static const bool enabled = [] {
        const char* value = std::getenv("WOLVRIX_FIRRTL_INGEST_PROFILE");
        return value && value[0] && value[0] != '0';
    }();
    return enabled;
}

double processCpuSeconds() {
    timespec value{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &value);
    return static_cast<double>(value.tv_sec) + static_cast<double>(value.tv_nsec) * 1e-9;
}

class StageTimer {
public:
    explicit StageTimer(const char* name) : enabled_(stageProfileEnabled()), name_(name) {
        if (enabled_) {
            wall_ = std::chrono::steady_clock::now();
            cpu_ = processCpuSeconds();
        }
    }
    ~StageTimer() {
        if (!enabled_) return;
        const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall_).count();
        std::cerr << "stage_profile name=" << name_ << " wall_s=" << wall
                  << " cpu_s=" << (processCpuSeconds() - cpu_) << '\n';
    }

private:
    bool enabled_ = false;
    const char* name_ = nullptr;
    std::chrono::steady_clock::time_point wall_{};
    double cpu_ = 0.0;
};

IntegerParameter integerParameter(std::string_view literal) {
    const bool negative = literal.front() == '-';
    if (negative) literal.remove_prefix(1);
    std::vector<unsigned> bits(1, 0);
    for (const char digit : literal) {
        unsigned carry = digit - '0';
        for (auto& bit : bits) { const unsigned value = bit * 10 + carry; bit = value & 1; carry = value >> 1; }
        while (carry) { bits.push_back(carry & 1); carry >>= 1; }
    }
    bits.resize(std::max<std::size_t>(32, bits.size() + 1), 0);
    if (negative) {
        unsigned carry = 1;
        for (auto& bit : bits) { const unsigned value = (bit ^ 1) + carry; bit = value & 1; carry = value >> 1; }
    }
    while (bits.size() > 32 && bits.back() == bits[bits.size() - 2]) bits.pop_back();
    IntegerParameter result; result.width = static_cast<uint32_t>(bits.size()); result.isSigned = true;
    for (auto bit = bits.rbegin(); bit != bits.rend(); ++bit) result.bits += char('0' + *bit);
    return result;
}

void flattenPort(const firrtl::Source& source, firrtl::TypeId id, PortLeafSignature leaf,
                 std::vector<PortLeafSignature>& leaves, std::unordered_set<std::string_view>& aliases,
                 std::size_t depth = 0) {
    if (depth > 256) throw std::invalid_argument("FIRRTL port type nesting or alias cycle exceeds limit");
    const auto& type = source.arena().types.at(id);
    leaf.isConst |= type.constant;
    using Kind = firrtl::TypeKind;
    if (type.kind == Kind::Alias) {
        const auto found = std::find_if(source.aliases().begin(), source.aliases().end(),
                                        [&](const auto& alias) { return alias.name == type.name; });
        if (found == source.aliases().end() || !aliases.insert(type.name).second)
            throw std::invalid_argument("unknown or cyclic FIRRTL type alias '" + std::string(type.name) + "'");
        flattenPort(source, found->type, std::move(leaf), leaves, aliases, depth + 1); aliases.erase(type.name); return;
    }
    if (type.kind == Kind::Vector) {
        leaf.shape.push_back(type.extent);
        leaf.shapeFieldDepths.push_back(leaf.fieldPath.size());
        if (!type.extent) leaf.requiresTypeResolution = true;
        flattenPort(source, type.element, std::move(leaf), leaves, aliases, depth + 1); return;
    }
    if (type.kind == Kind::Bundle) {
        for (const auto& field : type.fields) {
            auto child = leaf; child.fieldPath.emplace_back(field.name); child.name += "__DOT__" + std::string(field.name);
            if (field.flip) child.direction = child.direction == LeafDirection::Input ? LeafDirection::Output : LeafDirection::Input;
            flattenPort(source, field.type, std::move(child), leaves, aliases, depth + 1);
        }
        return;
    }
    if (type.kind == Kind::Probe || type.kind == Kind::RWProbe) {
        leaf.sourceType = type.kind == Kind::Probe ? "Probe" : "RWProbe"; leaf.requiresTypeResolution = true;
        flattenPort(source, type.element, std::move(leaf), leaves, aliases, depth + 1); return;
    }
    std::string kind;
    switch (type.kind) {
    case Kind::UInt: kind = "UInt"; break; case Kind::SInt: kind = "SInt"; break;
    case Kind::Clock: kind = "Clock"; break; case Kind::Reset: kind = "Reset"; break;
    case Kind::AsyncReset: kind = "AsyncReset"; break; case Kind::Analog: kind = "Analog"; break;
    case Kind::Integer: kind = "Integer"; break; case Kind::String: kind = "String"; break;
    case Kind::Bool: kind = "Bool"; break; case Kind::Double: kind = "Double"; break;
    case Kind::Path: kind = "Path"; break; case Kind::AnyRef: kind = "AnyRef"; break;
    case Kind::Inst: kind = "Inst"; break; case Kind::List: kind = "List"; break;
    case Kind::Enum: kind = "Enum"; break;
    default: throw std::invalid_argument("unsupported FIRRTL port type");
    }
    leaf.sourceType = leaf.sourceType.empty() ? kind : leaf.sourceType + "<" + kind + ">";
    leaf.isSigned = type.kind == Kind::SInt;
    if (type.kind == Kind::UInt || type.kind == Kind::SInt || type.kind == Kind::Analog) {
        if (type.width > std::numeric_limits<int32_t>::max()) throw std::invalid_argument("FIRRTL port width exceeds GRH range");
        leaf.elementWidth = static_cast<int32_t>(type.width);
        leaf.requiresTypeResolution |= type.width <= 0 || type.kind == Kind::Analog;
    } else if (type.kind == Kind::Clock || type.kind == Kind::Reset || type.kind == Kind::AsyncReset) {
        leaf.elementWidth = 1; leaf.requiresTypeResolution |= type.kind == Kind::Reset;
    } else {
        leaf.requiresTypeResolution = true;
        if (type.kind == Kind::String) leaf.valueType = core::ValueType::String;
        else if (type.kind == Kind::Double) leaf.valueType = core::ValueType::Real;
    }
    leaves.push_back(std::move(leaf));
}

} // namespace

ModuleSignature describeFirrtlModule(const firrtl::Source& source, const firrtl::Module& module) {
    ModuleSignature result;
    result.language = SourceLanguage::Firrtl; result.sourceUnit = source.unit();
    result.name = module.name; result.implementationName = module.implementation;
    result.external = module.kind == firrtl::ModuleKind::External || module.kind == firrtl::ModuleKind::Intrinsic ||
                      module.kind == firrtl::ModuleKind::ExternalClass;
    result.location = source.position(module.range);
    for (const auto& parameter : module.parameters) {
        ModuleParameter value; value.name = parameter.name;
        if (parameter.kind == firrtl::LiteralKind::Integer) value.value = integerParameter(parameter.value);
        else if (parameter.kind == firrtl::LiteralKind::RawString) value.value = RawStringParameter{firrtl::decodeString(parameter.value)};
        else value.value = firrtl::decodeString(parameter.value);
        result.parameters.push_back(std::move(value));
    }
    std::unordered_set<std::string_view> aliases;
    std::unordered_set<std::string> names;
    for (const auto& port : module.ports) {
        PortLeafSignature leaf; leaf.name = port.name; leaf.fieldPath.emplace_back(port.name); leaf.direction = port.direction;
        flattenPort(source, port.type, std::move(leaf), result.ports, aliases);
    }
    if (const auto index = source.findModule(module.name)) {
        if (const auto* fullReset = firrtl::detail::findFullReset(source, *index); fullReset && fullReset->addedPort) {
            PortLeafSignature leaf;
            leaf.name = fullReset->signal;
            leaf.fieldPath.push_back(fullReset->signal);
            leaf.direction = LeafDirection::Input;
            leaf.elementWidth = 1;
            leaf.sourceType = fullReset->kind == firrtl::detail::FullResetKind::Async ? "AsyncReset" : "UInt";
            result.ports.push_back(std::move(leaf));
        }
    }
    for (const auto& leaf : result.ports)
        if (!names.insert(leaf.name).second) throw std::invalid_argument("flattened FIRRTL port name collision '" + leaf.name + "'");
    return result;
}

InterfaceScanResult scanFirrtlInterfaces(const IngestRequest& request) {
    return detail::scanInterfacesWithCache(request, nullptr);
}

InterfaceScanResult detail::scanInterfacesWithCache(const IngestRequest& request, InterfaceCache* cache) {
    return scanFirrtlForLink(request, cache, nullptr);
}

InterfaceScanResult detail::scanFirrtlForLink(const IngestRequest& request, InterfaceCache* cache,
                                              std::vector<std::string>* identities) {
    InterfaceScanResult result;
    if (request.sources.empty()) {
        result.diagnostics.push_back({IngestSeverity::Error, "FIRRTL interface scan requires an input source", {}, "ingest-firrtl"});
        return result;
    }
    std::unordered_set<std::string> units;
    for (const auto& input : request.sources) {
        if (input.language != SourceLanguage::Firrtl) {
            result.diagnostics.push_back({IngestSeverity::Error, "mixed-language interface scanning is not supported yet", {}, "ingest-firrtl"});
            continue;
        }
        const auto unit = input.unit.empty() ? (input.path.is_absolute() ? input.path.filename().generic_string() : input.path.generic_string()) : input.unit;
        if (!units.insert(unit).second) {
            result.diagnostics.push_back({IngestSeverity::Error, "duplicate FIRRTL source unit '" + unit + "'", {}, "ingest-firrtl"}); continue;
        }
        const auto path = input.path.is_absolute() || request.inputRoot.empty() ? input.path : request.inputRoot / input.path;
        StageTimer indexTimer("firrtl_index");
        auto indexed = firrtl::indexFile(path, unit, request.firrtl);
        result.diagnostics.insert(result.diagnostics.end(), indexed.diagnostics.begin(), indexed.diagnostics.end());
        if (!indexed.success()) continue;
        const auto& implementation = firrtl::detail::Access::get(*indexed.source);
        for (const auto& top : request.tops) {
            if (!implementation.choicePorts.contains(top)) continue;
            const auto& declaration = implementation.modules.at(implementation.moduleNames.at(top));
            result.diagnostics.push_back({IngestSeverity::Error, "selected top requires unbound choice inputs",
                                          top, "ingest-firrtl", top, indexed.source->position(declaration.range)});
        }
        result.sourceOwners.push_back(indexed.source);
        const auto modules = indexed.source->modules();
        if (cache) cache->initialize(*indexed.source);
        const bool bounded = core::generationFlag("ingest-prune-nodes") && indexed.source->text().size() >= (128u << 20);
        std::vector<std::vector<IngestDiagnostic>> diagnostics(modules.size());
        std::vector<uint8_t> valid(modules.size());
        std::vector<std::exception_ptr> failures(modules.size());
        std::vector<std::size_t> jobs(modules.size());
        std::iota(jobs.begin(), jobs.end(), 0);
        std::stable_sort(jobs.begin(), jobs.end(), [&](std::size_t left, std::size_t right) {
            return modules[left].range.end - modules[left].range.begin > modules[right].range.end - modules[right].range.begin;
        });
        std::atomic<std::size_t> next{0};
        StageTimer parseTimer("firrtl_parse_interface_summary");
        const auto parse = [&, options = core::GenerationScope::current()] {
            const core::GenerationScope scope(options);
            for (;;) {
                const auto job = next.fetch_add(1, std::memory_order_relaxed);
                if (job >= jobs.size()) return;
                const auto index = jobs[job];
                if (cache && !cache->reused.empty() && cache->reused[index]) {
                    valid[index] = true;
                    continue;
                }
                try {
                    auto body = firrtl::detail::parseSharedModule(indexed.source, index);
                    valid[index] = body.success();
                    diagnostics[index] = std::move(body.diagnostics);
                    const auto kind = modules[index].kind;
                    if (valid[index] && (kind == firrtl::ModuleKind::Module || kind == firrtl::ModuleKind::Class)) {
                        // Semantic failures remain inside the summary until a
                        // reachable module's interface is evaluated.
                        const bool discard = bounded && body.sharedBody->arena.expressions.size() >= 32768;
                        firrtl::detail::sharedInterfaceSummary(indexed.source, index, request.firrtl, discard);
                    }
                } catch (...) { failures[index] = std::current_exception(); }
            }
        };
        const auto threads = std::min<std::size_t>(std::max<std::size_t>(1, request.firrtl.lowerThreads), jobs.size());
        // The dependency identity reads the same immutable mapping as the
        // parsers. Use one worker for large sources, retaining serial FNV order.
        std::future<std::string> digest;
        if (identities && threads > 1 && indexed.source->text().size() >= (1u << 20))
            digest = std::async(std::launch::async, sourceIdentity, indexed.source->text());
        if (threads <= 1) parse();
        else {
            std::vector<std::jthread> workers;
            workers.reserve(threads);
            for (std::size_t worker = digest.valid() ? 1 : 0; worker < threads; ++worker)
                workers.emplace_back(parse);
        }
        if (identities)
            identities->push_back(digest.valid() ? digest.get() : sourceIdentity(indexed.source->text()));
        bool parsed = true;
        for (std::size_t index = 0; index < modules.size(); ++index) {
            if (failures[index]) std::rethrow_exception(failures[index]);
            result.diagnostics.insert(result.diagnostics.end(), diagnostics[index].begin(), diagnostics[index].end());
            if (!valid[index]) parsed = false;
            // External bodies still go through fresh declaration, binding and
            // adapter validation. Only their successful parse is reusable.
            const auto kind = modules[index].kind;
            if (cache && !cache->verified.empty() && valid[index] &&
                (kind == firrtl::ModuleKind::External || kind == firrtl::ModuleKind::Intrinsic ||
                 kind == firrtl::ModuleKind::ExternalClass))
                cache->verified[index].emplace();
        }
        if (!parsed) continue;
        for (const auto& module : indexed.source->modules()) {
            try { result.modules.push_back(describeFirrtlModule(*indexed.source, module)); }
            catch (const std::exception& error) {
                result.diagnostics.push_back({IngestSeverity::Error, error.what(), std::string(module.name), "ingest-firrtl",
                                              std::string(module.name), indexed.source->position(module.range)});
            }
        }
    }
    result.success = std::none_of(result.diagnostics.begin(), result.diagnostics.end(),
                                  [](const auto& diagnostic) { return diagnostic.kind == IngestSeverity::Error; });
    return result;
}

IngestResult readFirrtl(const IngestRequest& request) {
    return readSources(request);
}

} // namespace wolvrix::lib::ingest
