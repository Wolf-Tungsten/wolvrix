#include "core/generation_options.hpp"
#include "emit/grhsim-emit/writer.hpp"

#include "backdoor_runtime_text.hpp"
#include "parallel_runtime_text.hpp"
#include "guarded_runtime_text.hpp"
#include "packed_logic_text.hpp"
#include "evolution_slice_runtime_text.hpp"
#include "runtime_text.hpp"
#include "snapshot_runtime_text.hpp"
#include "evolution_runtime_text.hpp"
#include "waveform_runtime_text.hpp"
#include "window_runtime_text.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace wolvrix::lib::transform::emit {
namespace {

struct File {
    std::string path;
    std::size_t lines = 0;
    std::size_t bytes = 0;
};

void indent(std::ostream& out, std::string_view text)
{
    while (!text.empty()) {
        const auto newline = text.find('\n');
        const auto line = text.substr(0, newline);
        if (!line.empty()) out << "    " << line;
        out << '\n';
        if (newline == std::string_view::npos) break;
        text.remove_prefix(newline + 1);
    }
}

std::string_view runtimeHeaderFor(const Skeleton& model)
{
    if (model.cacheGroups != 2 || model.stateCut) return runtimeHeader;
    static const auto parallel = [] {
        constexpr auto plan = runtimeHeader.find("class ComputePlan {");
        constexpr auto access = runtimeHeader.find("private:\n", plan);
        constexpr auto step = runtimeHeader.find("    struct Step {", access);
        constexpr auto end = runtimeHeader.find("    };", step);
        static_assert(plan < access && access < step && step < end && end != std::string_view::npos);
        std::string header(runtimeHeader);
        header.insert(end, "        const std::uint8_t* source = nullptr;\n");
        header.replace(access, std::string_view("private:\n").size(), parallelSources);
        return header;
    }();
    return parallel;
}

std::string_view runtimeFor(const Skeleton& model)
{
    if (model.cacheGroups <= 1 || model.stateCut) return runtimeSource;
    const auto compose = [](bool prefetch) {
        constexpr auto sched = runtimeSource.find("void ComputePlan::schedule(");
        constexpr auto begin = runtimeSource.find("    using Progress =", sched);
        constexpr auto end = runtimeSource.find("    longest_ = 0;", begin);
        constexpr auto wait = runtimeSource.find("        while (cursor < step.end) {", end);
        static_assert(sched != std::string_view::npos && sched < begin && begin < end && end < wait &&
                      wait != std::string_view::npos);
        std::ostringstream out;
        out << runtimeSource.substr(0, begin) << parallelAssignment;
        indent(out, runtimeSource.substr(begin, end - begin));
        out << parallelSelection;
        if (prefetch) out << "    linkSources();\n";
        out << runtimeSource.substr(end, wait - end);
        if (prefetch) out << parallelPrefetch;
        out << runtimeSource.substr(wait);
        return out.str();
    };
    if (model.cacheGroups == 2 && !model.stateCut) {
        static const auto dual = compose(true);
        return dual;
    }
    static const auto parallel = compose(false);
    return parallel;
}

using core::detail::FirrtlProvenance;
using core::detail::FirrtlSource;

constexpr std::string_view provenanceFile = "grhsim_provenance.fir";

std::string_view purposeName(CppPurpose purpose)
{
    constexpr std::array names{
        "operation", "persistent_load", "boundary", "activity", "state_guard",
        "state_write", "array_memory", "dispatch", "call", "other"
    };
    return names.at(static_cast<std::size_t>(purpose));
}

void writeField(std::ostream& out, std::string_view value)
{
    for (const auto character : value) {
        switch (character) {
        case '\\': out << "\\\\"; break;
        case '\t': out << "\\t"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        default: out << character; break;
        }
    }
}

CppPurpose linePurpose(std::string_view text, std::string_view function, core::OperationKind kind,
                       bool hasOperation, bool hasNode)
{
    namespace grh = wolvrix::lib::dialect::grh::op;
    namespace sim = wolvrix::lib::dialect::grhsim::op;
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos) return CppPurpose::Other;
    text.remove_prefix(first);
    const auto has = [&](std::string_view part) { return text.find(part) != std::string_view::npos; };
    if (function == "activateValue" || function == "activateBackwardValue" ||
        function == "activateState")
        return CppPurpose::Activity;
    if (has("grh_active_mask_") || has("activateBackward") || has("activateValue(") ||
        has("activateState(") || has("countActive(") || has("setActive(") || has("active_") ||
        has("activeWord")) {
        if (has("|=") || has("activate") || has("Active(") || has(".fill("))
            return CppPurpose::Activity;
    }
    if (has("grh_value_changed_") || has("grh_state_changed_"))
        return CppPurpose::Activity;
    if (has("_batch_") || has("_scope_") || has("_segment_") || has("compute_node_") ||
        has("nba_state_") || has("p_event(") || has("p_compute(") || has("p_nba(") ||
        has("p_input(") || has("p_output") || has("compute_word_"))
        return CppPurpose::Call;
    if (has("change_mask") || has("publish(") || has("previous != selected") ||
        has("previous = selected"))
        return CppPurpose::Boundary;
    if (function.starts_with("p_input"))
        return CppPurpose::Boundary;
    if (function.starts_with("p_output_effects") &&
        (has("dirty") || text.starts_with("case ") || text == "break;"))
        return CppPurpose::Dispatch;
    if (!hasOperation && function.starts_with("compute_word_") &&
        (text.starts_with("if (") || has("switch (") || has("~selected") ||
         text.starts_with("activeWord &=") || text.starts_with("activeWord =") ||
         text.starts_with("pending =") || has("perf_.computeBatchExecCount")))
        return CppPurpose::Dispatch;
    const auto destination = text.substr(0, text.find(" = "));
    if (destination.find("grh_load_") != std::string_view::npos && destination.size() < text.size())
        return CppPurpose::PersistentLoad;
    if (dialect::grhsim::isWriter(kind)) {
        if (has("!=") && (has("next") || has("cell"))) return CppPurpose::StateWrite;
        if (has("stateDiffers") || has("write_changed") || has("perf_.touched"))
            return CppPurpose::StateWrite;
        if (text.starts_with("if (") || text.starts_with("for (") || has("grh_write_enabled_"))
            return CppPurpose::StateGuard;
        if (has("cell") || has("row[")) return CppPurpose::ArrayMemory;
        return CppPurpose::StateWrite;
    }
    if (partition::isCall(kind)) return CppPurpose::Call;
    if (kind == grh::sliceArray || kind == grh::registerReadArrayPort ||
        kind == grh::combArrayUpdate || kind == grh::arrayCreate || has("grh_runtime::readmem("))
        return CppPurpose::ArrayMemory;
    if (kind == grh::registerReadPort || kind == grh::latchReadPort)
        return CppPurpose::PersistentLoad;
    if (has("next !=") || has("std::equal(") || has(" = next;") || has("std::copy(next") ||
        has("model_.io_"))
        return CppPurpose::Boundary;
    if (kind == grh::assign && has("grh_storage_")) return CppPurpose::PersistentLoad;
    if (kind == sim::edgeDetect || function.starts_with("p_compute") ||
        (!hasOperation && (hasNode || function.starts_with("compute_word_") || function == "eval")))
        return CppPurpose::Dispatch;
    if (hasOperation) return CppPurpose::Operation;
    return CppPurpose::Other;
}

using ProvenanceId = std::uint32_t;

ProvenanceId provenanceId(std::size_t value)
{
    if (value > std::numeric_limits<ProvenanceId>::max())
        throw std::overflow_error("F54 provenance ID exceeds 32 bits");
    return static_cast<ProvenanceId>(value);
}

void writeSite(std::ostream& out, ProvenanceId line, ProvenanceId cppLine, ProvenanceId node)
{
    // Explicit little-endian uint32 fields, independent of host byte order.
    const std::array fields{line, cppLine, node};
    std::array<unsigned char, 12> record{};
    for (std::size_t field = 0; field < fields.size(); ++field)
        for (std::size_t byte = 0; byte < 4; ++byte)
            record[field * 4 + byte] = static_cast<unsigned char>(fields[field] >> (byte * 8));
    out.write(reinterpret_cast<const char*>(record.data()), record.size());
}

template<class T>
void hashField(std::size_t& hash, const T& field)
{
    hash ^= std::hash<T>{}(field) + 0x9e3779b9U + (hash << 6) + (hash >> 2);
}

struct SourceHash {
    std::size_t operator()(const FirrtlSource& source) const
    {
        std::size_t hash = source.line;
        hashField(hash, source.file);
        hashField(hash, source.module);
        hashField(hash, source.instance);
        hashField(hash, source.scala);
        return hash;
    }
};

struct SourceSet {
    std::vector<ProvenanceId> sources; // Ordered, primary first.
    std::uint64_t truncated = 0;
    bool operator==(const SourceSet&) const = default;
};

struct SetHash {
    std::size_t operator()(const SourceSet& set) const
    {
        std::size_t hash = set.truncated;
        for (const auto source : set.sources) hashField(hash, source);
        return hash;
    }
};

template<class Key, class Hash>
class Dictionary {
public:
    ProvenanceId intern(Key key)
    {
        const auto id = provenanceId(entries_.size() + 1);
        const auto [entry, inserted] = index_.try_emplace(std::move(key), id);
        if (inserted) entries_.push_back(&entry->first);
        return entry->second;
    }

    const auto& entries() const { return entries_; }

private:
    std::unordered_map<Key, ProvenanceId, Hash> index_;
    std::vector<const Key*> entries_;
};

struct LineEntry {
    ProvenanceId set;
    CppPurpose purpose;
    bool synthetic;
    ProvenanceId cppLine;
    ProvenanceId node; // Node + 1, or zero when absent.
};

struct OperationEntry {
    core::OperationId operation;
    core::OperationKind kind;
    std::size_t width;
    ProvenanceId set;
};

struct OperationSite {
    ProvenanceId line;
    std::size_t operation;
    std::string_view role;
};

struct UnitProvenance {
    ProvenanceId firstLine = 0;
    Dictionary<FirrtlSource, SourceHash> sources;
    Dictionary<SourceSet, SetHash> sets;
    std::vector<LineEntry> lines;
    std::vector<OperationEntry> operations;
    std::vector<OperationSite> operationSites;
};

ProvenanceId nodeId(partition::NodeId node)
{
    return node == partition::noNode ? 0 : provenanceId(node + 1);
}

class ProvenanceWriter {
public:
    ProvenanceWriter(const Skeleton& model, UnitProvenance& unit)
        : graph_(*model.provenanceGraph), nodes_(model.nodeProvenance), unit_(unit)
    {
        for (const auto& entry : graph_.owner().graphs())
            graphs_.emplace(entry.second->id().index, entry.second.get());
    }

    ProvenanceId mark(std::ostream& out, CppPurpose purpose, const CppOrigin* origin,
                      std::size_t cppLine)
    {
        const auto attribution = lookup(origin);
        const auto node = origin ? nodeId(origin->node) : 0;
        const auto physicalLine = provenanceId(cppLine);
        const auto id = lineId(purpose, attribution, node, physicalLine);
        out << "#line " << id << " \"" << provenanceFile << "\"\n";
        writeSite(*sites, id, physicalLine, node);
        if (origin) {
            if (origin->operation) recordOperation(id, origin->operation, "primary");
            for (const auto operation : origin->additionalOperations)
                recordOperation(id, operation, "contributor");
            if (origin->servedValue) {
                const auto producer = owningGraph(origin->servedValue.graph).valueDef(origin->servedValue);
                if (producer) recordOperation(id, producer, "value_producer");
            }
        }
        return id;
    }

    void writeDispatch(std::ostream& out, std::span<const partition::NodeId> computeSlots)
    {
        out << "function\tnode\tline\n";
        for (std::size_t position = 0; position < computeSlots.size(); ++position) {
            const auto node = computeSlots[position];
            const auto attribution = intern(nodes_[node], true);
            const auto id = lineId(CppPurpose::Dispatch, attribution, nodeId(node), 0);
            out << "compute_word_" << position / activityWordBits << '\t' << node << '\t' << id << '\n';
        }
    }

    core::OperationKind kind(const CppOrigin* origin) const
    {
        return origin && !origin->synthetic && origin->operation
            ? owningGraph(origin->operation.graph).opKind(origin->operation) : core::OperationKind{};
    }

    void resetFunction() { cache_.clear(); }

    std::ostream* sites = nullptr;
    std::ostream* functions = nullptr;

private:
    struct Attribution {
        ProvenanceId set;
        bool synthetic;
    };

    ProvenanceId lineId(CppPurpose purpose, Attribution attribution, ProvenanceId node,
                        ProvenanceId cppLine)
    {
        // A virtual ID names a generated site. Different sites can share sources
        // while representing different operations or different branch purposes.
        const auto id = provenanceId(unit_.firstLine + unit_.lines.size());
        unit_.lines.push_back({attribution.set, purpose, attribution.synthetic, cppLine, node});
        return id;
    }

    void recordOperation(ProvenanceId line, core::OperationId operation, std::string_view role)
    {
        const auto [entry, inserted] = operationIds_.try_emplace(operation, unit_.operations.size());
        if (inserted) {
            const auto& graph = owningGraph(operation.graph);
            const auto attribution = intern(core::detail::firrtlProvenance(graph, operation), false);
            unit_.operations.push_back({operation, graph.opKind(operation),
                                        guide::emissionSizeWidth(graph, operation), attribution.set});
        }
        unit_.operationSites.push_back({line, entry->second, role});
    }

    const core::Graph& owningGraph(core::GraphId id) const
    {
        if (id == graph_.id()) return graph_;
        const auto found = graphs_.find(id.index);
        if (found == graphs_.end() || found->second->id() != id)
            throw std::invalid_argument("Missing C++ provenance source graph");
        return *found->second;
    }

    Attribution intern(const FirrtlProvenance& value, bool synthetic)
    {
        SourceSet set;
        set.truncated = value.truncated;
        set.sources.reserve(value.sources.size());
        for (const auto& source : value.sources) set.sources.push_back(unit_.sources.intern(source));
        return {unit_.sets.intern(std::move(set)), synthetic || value.synthetic};
    }

    Attribution lookup(const CppOrigin* origin)
    {
        const auto [entry, inserted] = cache_.try_emplace(origin);
        if (!inserted) return entry->second;
        if (!origin || (!origin->operation && !origin->servedValue)) {
            static const FirrtlProvenance shared;
            const auto& value = !origin || origin->node == partition::noNode ? shared : nodes_[origin->node];
            return entry->second = intern(value, !origin || origin->synthetic);
        }
        auto value = origin->servedValue
            ? core::detail::firrtlValueProvenance(owningGraph(origin->servedValue.graph), origin->servedValue)
            : core::detail::firrtlProvenance(owningGraph(origin->operation.graph), origin->operation);
        for (const auto operation : origin->additionalOperations) {
            auto extra = core::detail::firrtlProvenance(owningGraph(operation.graph), operation);
            value.truncated += extra.truncated;
            value.sources.insert(value.sources.end(), std::make_move_iterator(extra.sources.begin()),
                                 std::make_move_iterator(extra.sources.end()));
        }
        if (!origin->additionalOperations.empty()) {
            const auto order = [](const FirrtlSource& source) {
                return std::tie(source.file, source.line, source.instance, source.module, source.scala);
            };
            std::ranges::sort(value.sources, {}, order);
            const auto duplicates = std::ranges::unique(value.sources);
            value.sources.erase(duplicates.begin(), duplicates.end());
        }
        return entry->second = intern(value, origin->synthetic);
    }

    const core::Graph& graph_;
    std::span<const FirrtlProvenance> nodes_;
    UnitProvenance& unit_;
    std::unordered_map<std::uint32_t, const core::Graph*> graphs_;
    std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash> operationIds_;
    std::unordered_map<const CppOrigin*, Attribution> cache_;
};
void writeSignature(std::ostream& out, const ModelFunction& function, std::string_view prefix = {},
                    bool qualifiedResult = true)
{
    auto result = std::string_view(function.result);
    if (!qualifiedResult && result.ends_with("::PerfCounters"))
        result = "PerfCounters";
    // Keep cold splitting from moving hot fragments across cluster boundaries,
    // while letting cold functions land in .text.unlikely instead of .text.grhsim.<g>.
    if (!function.cold && function.cacheGroup && !prefix.empty())
        out << "GRHSIM_GROUP_TEXT(" << function.cacheGroup << ") ";
    if (!function.cold && function.pageAligned && !function.isPublic) out << "[[gnu::aligned(4096)]] ";
    if (function.cold) out << "[[gnu::cold]] ";
    out << result << ' ' << prefix << function.name << '('
        << function.parameters << ')' << function.qualifiers;
}

struct BackdoorMethod {
    std::string_view name, parameter, argument;
    bool write;
};

constexpr BackdoorMethod backdoorMethods[] = {
    {"backdoor_read_logic", "std::span<std::uint64_t> words", "words", false},
    {"backdoor_write_logic", "std::span<const std::uint64_t> words", "words", true},
    {"backdoor_read_real", "double& value", "&value", false},
    {"backdoor_write_real", "double value", "value", true},
    {"backdoor_read_string", "std::string& value", "&value", false},
    {"backdoor_write_string", "std::string_view value", "value", true},
};

void backdoorSignature(std::ostream& out, const BackdoorMethod& method, std::string_view prefix = {})
{
    out << prefix << "BackdoorStatus " << prefix << method.name << "(std::uint32_t state_id, "
        << method.parameter << ')' << (method.write ? "" : " const");
}

void renderHeader(std::ostream& out, const Skeleton& model)
{
    out << "// Generated by grhsim-emit.\n#pragma once\n\n"
        << "#include <array>\n#include <cstdint>\n#include <cstdio>\n"
        << "#include <memory>\n#include <string>\n\n";
    if (model.maxNativeWidth > 64)
        out << "#if !defined(__BITINT_MAXWIDTH__) || __BITINT_MAXWIDTH__ < "
            << model.maxNativeWidth << "\n"
            << "#error \"event-staged model requires _BitInt support up to "
            << model.maxNativeWidth << " bits\"\n#endif\n\n";
    if (model.snapshot) out << "#include <cstddef>\n#include <functional>\n\n";
    if (model.backdoor) out << "#include <span>\n#include <string_view>\n\n";
    if (model.guarded.fallback) out << "namespace grh_runtime { struct Replay; }\n";
    out << runtimeOptions << "\nclass " << model.className << " {\npublic:\n";
    if (model.guarded.fast) out << "    bool using_fallback() const;\n";
    if (model.guarded.fallback) out << "    grh_runtime::Replay& replay_log();\n";
    if (core::generationOption("bindings")) out << "    class Debug;\n";
    if (model.backdoor) {
        out << "    enum class BackdoorStatus : std::uint8_t {\n"
               "        ok, invalid_state_id, wrong_type, wrong_word_count, wrong_phase\n    };\n";
        for (const auto& method : backdoorMethods) {
            out << "    ";
            backdoorSignature(out, method);
            out << ";\n";
        }
    }
    for (const auto& declaration : model.publicMembers)
        indent(out, declaration);
    for (const auto& function : model.functions) {
        if (!function.isPublic) continue;
        out << "    ";
        writeSignature(out, function);
        out << ";\n";
    }
    if (model.snapshot)
        out << "    void save_snapshot(const std::function<void(void*, std::size_t)>& write) const;\n"
               "    void load_snapshot(const std::function<void(void*, std::size_t)>& read);\n";
    out << "\nprivate:\n    struct Impl;\n    std::unique_ptr<Impl> impl_;\n};\n";
}

void renderInternal(std::ostream& out, const Skeleton& model, std::string_view header,
                    std::string_view runtime, std::string_view tables)
{
    out << "// Generated by grhsim-emit.\n#pragma once\n\n"
        << "#include \"" << header << "\"\n#include \"" << runtime << "\"\n"
        << "#include \"" << tables << "\"\n\n"
        << "#include <algorithm>\n#include <array>\n#include <bitset>\n"
        << "#include <cstddef>\n#include <cstdint>\n#include <cstdio>\n#include <limits>\n"
        << "#include <span>\n#include <stdexcept>\n#include <string_view>\n#include <utility>\n";
    if (model.guarded.fast) out << "#include \"" << model.fileStem << "_fallback.hpp\"\n";
    if (model.guarded.fast || model.guarded.fallback) out << guardedRuntime;
    if (model.activityDrivenOutputs) out << "#include <bit>\n";
    if (model.dynamicCounts) out << "#include <string>\n";
    if (model.sampleState) out << "#include \"" << model.fileStem << "_sampling.hpp\"\n";
    if (model.evolution) out << "#include \"" << model.fileStem << "_evolution.hpp\"\n";
    out << '\n';

    for (const auto& declaration : model.declarations)
        out << declaration << '\n';
    if (!model.declarations.empty()) out << '\n';

    out << "struct " << model.className << "::Impl {\n";
    if (model.guarded.fast || model.guarded.fallback)
        out << "    grh_runtime::Replay replay_{};\n";
    if (model.guarded.fast) {
        out << "    struct Inputs {\n";
        for (const auto& name : model.guarded.inputs)
            out << "        decltype(" << model.className << "::" << name << ") " << name << ";\n";
        out << "    };\n    std::deque<Inputs> history_;\n"
               "    std::unique_ptr<" << model.className << "_Fallback> fallback_;\n"
               "    bool initialized_ = false;\n";
    }
    for (const auto& declaration : model.privateMembers)
        indent(out, declaration);
    for (const auto& function : model.functions) {
        out << "    ";
        writeSignature(out, function, {}, false);
        out << ";\n";
    }
    out << "    void sync_observer() {"
        << (model.deferNegedge ? " flush_negedge();" : "")
        << (model.simThreads > 1 ? " mt_pool_.quiesceHierFast();" : "")
        << ((model.deferNegedge || model.simThreads > 1) ? " " : "") << "}\n";
    if (model.snapshot)
        out << "    void snapshot(const std::function<void(void*, std::size_t)>& transfer, bool loading);\n";
    if (model.evolution) {
        out << "    void grh_evolution_before_eval();\n"
               "    void grh_evolution_after_eval();\n";
    }
    out << "    std::size_t grh_mapped_bytes_ = 0;\n";
    out << "};\n";
}

// Include logic and constant tables, not just names and sizes: two circuits
// with the same state layout may compute different next states.
std::uint64_t snapshotIdentity(const Skeleton& model)
{
    std::uint64_t hash = UINT64_C(14695981039346656037);
    const auto add = [&](std::string_view text) {
        for (const unsigned char byte : text) hash = (hash ^ byte) * UINT64_C(1099511628211);
        hash = (hash ^ 255) * UINT64_C(1099511628211);
    };
    add(model.className);
    add(std::to_string(model.simThreads));
    add(std::to_string(model.cacheGroups));
    add(runtimeOptions);
    add(runtimeHeaderFor(model));
    add(runtimeFor(model));
    add(progsynth::kProgsynthRuntimeHeader);
    add(progsynth::kProgsynthRuntimeSource);
    for (const auto& field : model.publicMembers) add(field);
    for (const auto& field : model.privateMembers) add(field);
    for (const auto& field : model.snapshotFields) add(field);
    for (const auto& function : model.functions) {
        add(function.name);
        add(function.parameters);
        add(function.tableDefinition);
        for (const auto& statement : function.statements) add(statement.code);
    }
    for (const auto& table : model.tables) {
        add(table.name);
        for (const auto entry : table.entries) add(std::to_string(entry));
    }
    return hash;
}

void renderSnapshot(std::ostream& out, const Skeleton& model)
{
    const auto prefix = model.className + "::";
    out << snapshotArchiveSource
        << "\nvoid " << prefix << "Impl::snapshot(const std::function<void(void*, std::size_t)>& transfer, bool loading)\n"
        << "{\n";
    if (model.deferNegedge) out << "    flush_negedge();\n";
    if (model.simThreads > 1) out << "    mt_pool_.quiesceHierFast();\n";
    out << "    GrhSnapshotArchive archive(transfer, loading, UINT64_C(" << snapshotIdentity(model) << "), sizeof(Impl));\n"
        << "    runtime_.snapshot(archive);\n";
    for (const auto& field : model.snapshotFields) out << "    archive.field(" << field << ");\n";
    out << "    archive.finish();\n";
    if (model.hasStateShadows) out << "    if (loading) sync_shadows();\n";
    out << "}\n"
        << "\nvoid " << prefix << "save_snapshot(const std::function<void(void*, std::size_t)>& write) const\n"
        << "{\n    impl_->snapshot(write, false);\n}\n"
        << "\nvoid " << prefix << "load_snapshot(const std::function<void(void*, std::size_t)>& read)\n"
        << "{\n    impl_->snapshot(read, true);\n}\n";
}

void renderDynamicCounts(std::ostream& out, const Skeleton& model)
{
    const auto impl = model.className + "::Impl::";
    out << "\nvoid " << impl << R"cpp(observeDynamicCounts()
{
    const auto stride = std::max(std::uint64_t{1}, grh_counts_.evalsPerCycle);
    if (grh_counts_.path.empty() || perf_.evalCount < grh_counts_.offset) return;
    const auto evals = perf_.evalCount - grh_counts_.offset;
    if (evals % stride != 0) return;
    const auto cycles = evals / stride;
    if (cycles == 0) saveDynamicCounts(".0.bin");
    if (cycles == 8000) saveDynamicCounts(".8000.bin");
    if (cycles == 24000) saveDynamicCounts(".24000.bin");
    if (cycles == 1 || cycles % 250 == 0) saveDynamicCounts(".latest.bin");
}

void )cpp" << impl << R"cpp(saveDynamicCounts(const char* suffix) const noexcept
{
    if (grh_counts_.path.empty() || perf_.evalCount < grh_counts_.offset) return;
    const auto stride = std::max(std::uint64_t{1}, grh_counts_.evalsPerCycle);
    const auto evals = perf_.evalCount - grh_counts_.offset;
    if (evals % stride != 0) return;
    const std::uint64_t header[] = {1, grh_count_exec_.size(), evals / stride,
        perf_.evalCount, perf_.totalRoundCount, grh_count_attempts_, grh_count_transitions_};
    try {
        const auto path = grh_counts_.path + suffix;
        const auto temporary = path + ".tmp";
        if (auto* stream = std::fopen(temporary.c_str(), "wb")) {
            const auto complete =
                std::fwrite(header, sizeof(header), 1, stream) == 1 &&
                std::fwrite(grh_count_exec_.data(), sizeof(std::uint64_t), grh_count_exec_.size(), stream)
                    == grh_count_exec_.size() &&
                std::fwrite(grh_count_changed_.data(), sizeof(std::uint64_t), grh_count_changed_.size(), stream)
                    == grh_count_changed_.size();
            const auto closed = std::fclose(stream) == 0;
            if (complete && closed && std::rename(temporary.c_str(), path.c_str()) == 0) return;
            std::remove(temporary.c_str());
        }
        std::fprintf(stderr, "Cannot write GRHSIM dynamic counts %s\n", path.c_str());
    } catch (...) {
        std::fputs("Cannot prepare GRHSIM dynamic count output\n", stderr);
    }
}
)cpp";
}

void renderBackdoor(std::ostream& out, const Skeleton& model)
{
    const auto& plan = *model.backdoor;
    const auto prefix = model.className + "::";
    out << "\nnamespace {\nusing BackdoorStatus = " << prefix << "BackdoorStatus;\n" << backdoorRuntime;
    if (!plan.states.empty()) {
        out << "    if (id >= " << plan.states.size() << ") return BackdoorStatus::invalid_state_id;\n"
            << "    static constexpr const std::uint32_t* shards[] = {\n";
        for (const auto& table : model.tables)
            if (table.backdoorShard) out << "        " << table.name << ",\n";
        out << "    };\n"
            << "    constexpr std::size_t perShard = " << BackdoorPlan::statesPerShard << ";\n"
            << "    const auto* row = shards[id / perShard] + 3 * (id % perShard);\n"
            << "    switch (row[0]) {\n";
        for (std::size_t pool = 0; pool < plan.poolCount; ++pool)
            out << "    case " << pool << ": return backdoorCell(model.grh_state_" << pool
                << "[row[1]], row[2], request);\n";
        out << "    }\n";
    } else {
        out << "    (void)id;\n    (void)request;\n";
    }
    out << "    return BackdoorStatus::invalid_state_id;\n}\n} // namespace\n";
    for (const auto& method : backdoorMethods) {
        out << '\n';
        backdoorSignature(out, method, prefix);
        out << "\n{\n";
        if (model.deferNegedge) out << "    impl_->flush_negedge();\n";
        if (model.simThreads > 1) out << "    impl_->mt_pool_.quiesceHierFast();\n";
        out << "    const auto status = backdoorAccess(*impl_, state_id, " << method.argument << ");\n";
        if (method.write)
            out << "    if (status == BackdoorStatus::ok) impl_->backdoor_mark_all_dirty();\n";
        out << "    return status;\n}\n";
    }
}

void renderGuardedEval(std::ostream& out, const Skeleton& model)
{
    const auto& plan = model.guarded;
    out << "auto& fast = *impl_;\n"
           "    auto& slow = fast.fallback_;\n"
           "    bool interrupted = false;\n"
           "    if (!slow) {\n"
           "        constexpr std::size_t budget = 128u << 20;\n"
           "        if (fast.history_.size() * sizeof(Impl::Inputs) + fast.replay_.bytes < budget";
    for (const auto& name : plan.masks)
        out << "\n            && !grh_runtime::hasMask(this->" << name << ")";
    out << ") {\n            fast.history_.push_back({";
    for (const auto& name : plan.inputs) out << "this->" << name << ", ";
    out << "});\n"
           "            try { fast.eval(); return; }\n"
           "            catch (const grh_runtime::UnknownWrite&) { interrupted = true; }\n"
           "        }\n"
           "        RuntimeOptions options;\n"
           "        options.plusargs = fast.runtime_.plusargs;\n"
           "        slow = std::make_unique<" << model.className << "_Fallback>(options);\n"
           "        if (fast.initialized_) slow->init(" << (model.randomInit ? "fast.init_seed_" : "") << ");\n"
           "        auto& log = slow->replay_log();\n"
           "        log = std::move(fast.replay_);\n"
           "        log.mode = grh_runtime::Replay::Mode::Restore;\n"
           "        for (const auto& frame : fast.history_) {\n";
    for (const auto& name : plan.inputs) out << "            slow->" << name << " = frame." << name << ";\n";
    out << "            if (interrupted && &frame == &fast.history_.back())\n"
           "                log.mode = grh_runtime::Replay::Mode::Interrupted;\n"
           "            slow->eval();\n"
           "        }\n"
           "        log.finish();\n"
           "        std::deque<Impl::Inputs>().swap(fast.history_);\n"
           "    }\n"
           "    if (!interrupted) {\n";
    for (const auto& name : plan.inputs) out << "        slow->" << name << " = this->" << name << ";\n";
    out << "        slow->eval();\n    }\n";
    for (const auto& name : plan.outputs) out << "    this->" << name << " = slow->" << name << ";\n";
    out << "}\n";
}

// Keep collection executables relocatable, including their task-to-state mapping.
void embedProfileFile(std::ostream& out, const std::filesystem::path& root, const char* name)
{
    std::ifstream file(root / name, std::ios::binary);
    std::string data((std::istreambuf_iterator<char>(file)), {});
    if (file.bad() || data.empty() || data.find(")grhsim_raw\"") != std::string::npos)
        throw std::runtime_error(std::string("invalid design profile metadata: ") + name);
    out << "R\"grhsim_raw(" << data << ")grhsim_raw\"";
}

void renderApi(std::ostream& out, const Skeleton& model, std::string_view internal, const char* archive)
{
    if (bool(archive) != bool(model.evolution))
        throw std::invalid_argument("profile collection requires a state recorder");
    out << "#include \"" << internal << "\"\n\n#include <cstdint>\n#include <cstdlib>\n#include <limits>\n#include <new>\n"
        << "#if defined(__linux__)\n#include <sys/mman.h>\n#endif\n";
    if (model.backdoor) out << "#include <variant>\n";
    out << '\n';
    if (archive) out << evolutionSliceRuntime;
    const auto prefix = model.className + "::";
    if (model.guarded.fast)
        out << "bool " << prefix << "using_fallback() const { return bool(impl_->fallback_); }\n";
    if (model.guarded.fallback)
        out << "grh_runtime::Replay& " << prefix << "replay_log() { return impl_->replay_; }\n";
    // Aggregate initialization avoids Clang's 16-bit constructor-initializer count.
    // Keeping allocation outside the aggregate initializer bounds optimization time.
    out << prefix << model.className << "() : " << model.className << "(RuntimeOptions{"
        << (model.dynamicCounts ? ".counts = Impl::default_counts()" : "") << "}) {}\n"
        << prefix << model.className << "(const RuntimeOptions& options)\n{\n";
    if (archive) {
        out << R"cpp(    auto capture = options;
    capture.schedule.taskPath.clear();
    std::unique_ptr<grh_evolution::SliceSink> slice;
    SliceOptions policy(options.plusargs);
    if (!policy.disabled)
        slice = std::make_unique<EvolutionSlice>(std::move(policy), )cpp" << std::quoted(model.fileStem.substr(7))
            << ", capture,\n            ";
        embedProfileFile(out, archive, "profile.json");
        if (std::filesystem::exists(std::filesystem::path(archive) / "warmstart-dag.json")) {
            out << ",\n            ";
            embedProfileFile(out, archive, "warmstart-dag.json");
            out << ",\n            ";
            embedProfileFile(out, archive, "island-assign.tsv");
        } else {
            out << ", \"\", \"\"";
        }
        out << ");\n";
    }
    out << "    const auto construct = " << (archive ? "[&slice]" : "[]") << "(void* storage, " << model.className
        << "& model, [[maybe_unused]] const RuntimeOptions& config) __attribute__((noinline)) {\n"
        << "        return ::new (storage) Impl{.model_ = model";
    if (model.simThreads > 1)
        out << ", .mt_pool_ = grh_runtime::ThreadPool{" << model.simThreads
            << ", grh_runtime::applySchedulePlusargs(config.schedule, config.plusargs)}";
    if (model.sampleState) out << ", .grh_sample_ = grh_sampling::Runtime{config.sample}";
    if (model.evolution) out << ", .grh_evolution_ = grh_evolution::Writer{std::move(slice)}";
    if (model.dynamicCounts) out << ", .grh_counts_ = config.counts";
    out << "};\n"
        << "    };\n"
        << "    constexpr auto alignment = std::align_val_t{alignof(Impl)};\n"
        << "    constexpr bool overAligned = alignof(Impl) > __STDCPP_DEFAULT_NEW_ALIGNMENT__;\n"
        << "    void* storage = nullptr;\n"
        << "    std::size_t mappedBytes = 0;\n"
        << "#if defined(__linux__)\n"
        << "    constexpr std::size_t huge = std::size_t{2} << 20;\n"
        << "    if (sizeof(Impl) >= huge && options.hugePages) {\n"
        << "        const std::size_t alignedSize = ((sizeof(Impl) + huge - 1) / huge) * huge;\n"
        << "        if (alignedSize >= sizeof(Impl) && alignedSize <= std::numeric_limits<std::size_t>::max() - huge) {\n"
        << "            void* raw = ::mmap(nullptr, alignedSize + huge, PROT_READ | PROT_WRITE,\n"
        << "                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);\n"
        << "            if (raw != MAP_FAILED) {\n"
        << "                const auto base = reinterpret_cast<std::uintptr_t>(raw);\n"
        << "                const auto aligned = (base + huge - 1) & ~(huge - 1);\n"
        << "                if (aligned > base) ::munmap(raw, aligned - base);\n"
        << "                const auto tail = (base + alignedSize + huge) - (aligned + alignedSize);\n"
        << "                if (tail > 0) ::munmap(reinterpret_cast<void*>(aligned + alignedSize), tail);\n"
        << "                storage = reinterpret_cast<void*>(aligned);\n"
        << "                mappedBytes = alignedSize;\n"
        << "                ::madvise(storage, mappedBytes, MADV_HUGEPAGE);\n"
        << "            }\n"
        << "        }\n"
        << "    }\n"
        << "#endif\n"
        << "    if (!storage) {\n"
        << "        storage = overAligned\n"
        << "            ? ::operator new(sizeof(Impl), alignment)\n"
        << "            : ::operator new(sizeof(Impl));\n"
        << "    }\n"
        << "    try {\n"
        << "        auto* ptr = construct(storage, *this, " << (archive ? "capture" : "options") << ");\n"
        << "        ptr->grh_mapped_bytes_ = mappedBytes;\n";
    if (model.hasStateShadows) out << "        ptr->init_shadow_pools();\n";
    out << "        impl_.reset(ptr);\n"
        << "    } catch (...) {\n"
        << "#if defined(__linux__)\n"
        << "        if (mappedBytes) {\n"
        << "            ::munmap(storage, mappedBytes);\n"
        << "            throw;\n"
        << "        }\n"
        << "#endif\n"
        << "        if constexpr (overAligned) {\n"
        << "            ::operator delete(storage, alignment);\n"
        << "        } else {\n"
        << "            ::operator delete(storage);\n"
        << "        }\n"
        << "        throw;\n"
        << "    }\n"
        << "    impl_->runtime_.plusargs = options.plusargs;\n"
        << "    if (!options.instancePath.empty()) impl_->runtime_.setScope(options.instancePath, options.scopePrefixToStrip);\n}\n"
        << prefix << '~' << model.className << "()\n{\n";
    if (model.simThreads > 1) {
        out << "    if (impl_) impl_->mt_pool_.quiesceHierFast();\n";
    }
    if (archive) {
        out << R"cpp(    bool profileReady = true;
    try {
        if (impl_) impl_->grh_evolution_.flush();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "grhsim: cannot finish design profile: %s\n", error.what());
        profileReady = false;
    }
)cpp";
    }
    if (model.dynamicCounts) {
        out << R"cpp(    if (impl_) {
        impl_->saveDynamicCounts(".latest.bin");
        if (!impl_->grh_counts_.path.empty()) {
            std::fprintf(stderr, "GRHSIM_DISPATCH scanned_words=%llu nonempty_words=%llu eligible_words=%llu "
                                 "event_blocks=%llu event_total=%llu\n",
                         static_cast<unsigned long long>(impl_->grh_count_scanned_words_),
                         static_cast<unsigned long long>(impl_->grh_count_nonempty_words_),
                         static_cast<unsigned long long>(impl_->grh_count_eligible_words_),
                         static_cast<unsigned long long>(impl_->grh_count_event_blocks_),
                         static_cast<unsigned long long>(impl_->grh_count_event_total_));
        }
    }
)cpp";
    }
    out << "    if (auto* ptr = impl_.release()) {\n"
        << "        const auto mappedBytes = ptr->grh_mapped_bytes_;\n";
    if (archive)
        out << "        auto slice = ptr->grh_evolution_.takeSlice();\n";
    out << "        ptr->~Impl();\n";
    if (archive) {
        // Publish only after both the recorder and the task pool have finished.
        out << R"cpp(        try {
            if (slice && profileReady) slice->publish();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "grhsim: cannot publish design profile: %s\n", error.what());
        }
)cpp";
    }
    out << "#if defined(__linux__)\n"
        << "        if (mappedBytes) {\n"
        << "            ::munmap(ptr, mappedBytes);\n"
        << "            return;\n"
        << "        }\n"
        << "#endif\n"
        << "        constexpr auto alignment = std::align_val_t{alignof(Impl)};\n"
        << "        if constexpr (alignof(Impl) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {\n"
        << "            ::operator delete(ptr, alignment);\n"
        << "        } else {\n"
        << "            ::operator delete(ptr);\n"
        << "        }\n"
        << "    }\n}\n";
    if (model.dynamicCounts) renderDynamicCounts(out, model);
    for (const auto& function : model.functions) {
        if (!function.isPublic) continue;
        out << '\n';
        writeSignature(out, function, prefix);
        out << "\n{\n    ";
        if (model.deferNegedge && function.name != "eval")
            out << "impl_->flush_negedge();\n    ";
        if (model.randomInit && function.name == "init")
            out << "init(1);\n}\n\nvoid " << prefix << "init(std::uint64_t seed)\n{\n    impl_->init_seed_ = seed;\n    ";
        if (model.guarded.fast) {
            if (function.name == "eval") {
                renderGuardedEval(out, model);
                continue;
            }
            if (function.name == "init")
                out << "impl_->fallback_.reset();\n    impl_->history_.clear();\n"
                       "    impl_->replay_ = {};\n    impl_->initialized_ = true;\n    ";
            else if (function.name == "dumpState")
                out << "if (impl_->fallback_) return impl_->fallback_->dumpState(stream);\n    ";
        }
        if (function.result != "void") out << "return ";
        out << "impl_->" << function.name << '(' << function.arguments << ");\n}\n";
    }
    if (model.snapshot) renderSnapshot(out, model);
    if (model.backdoor) renderBackdoor(out, model);
    if (model.evolution) {
        const auto& plan = *model.evolution;
        out << "\nnamespace {\n"
            << "constinit const grh_evolution::InputDesc kGrhEvolutionInputs[] = {\n";
        for (const auto& in : plan.inputs) {
            out << "    {" << std::quoted(in.name) << ", " << in.width << "u},\n";
        }
        if (plan.inputs.empty())
            out << "    {\"\", 0u},\n";
        out << "};\n"
            << "constinit const grh_evolution::StateDesc kGrhEvolutionStates[] = {\n";
        for (const auto& st : plan.states) {
            const std::uint32_t leafW = static_cast<std::uint32_t>(std::max<std::int32_t>(1, st.type.leafWidth()));
            const std::uint32_t leafCnt = st.type.shape.empty()
                ? 1u
                : static_cast<std::uint32_t>(std::max<std::int64_t>(1, st.type.width / leafW));
            const std::uint32_t leafBytes = (std::min<std::uint32_t>(leafW, 2048u) + 7u) / 8u;
            out << "    {" << std::quoted(st.symbol) << ", " << st.pool << "u, " << st.slot << "u, "
                << leafW << "u, " << leafCnt << "u, " << leafBytes << "u, "
                << (st.type.shape.empty() ? "0u" : "1u") << "},\n";
        }
        if (plan.states.empty())
            out << "    {\"\", 0u, 0u, 0u, 0u, 0u, 0u},\n";
        out << "};\n\n"
            << "template<class Impl>\n"
            << "std::uint64_t grhEvolutionReadInput(const Impl& impl, std::uint32_t idx)\n{\n"
            << "    switch (idx) {\n";
        for (std::size_t i = 0; i < plan.inputs.size(); ++i) {
            out << "    case " << i << "u: return grh_evolution::readInputLow64(impl."
                << plan.inputs[i].member << ", " << plan.inputs[i].width << "u);\n";
        }
        out << "    default: return 0ULL;\n    }\n}\n\n"
            << "template<class Impl, class Fn>\n"
            << "void grhEvolutionVisitState(const Impl& impl, const grh_evolution::StateDesc& st, Fn&& fn)\n{\n"
            << "    switch (st.pool) {\n";
        for (std::size_t pool = 0; pool < plan.poolCount; ++pool) {
            out << "    case " << pool << "u: grh_evolution::visitCell(impl.grh_state_" << pool
                << "[st.slot], st.width, fn); return;\n";
        }
        out << "    default: return;\n    }\n}\n"
            << "} // namespace\n\n"
            << "void " << prefix << "Impl::grh_evolution_before_eval()\n{\n"
            << "    grh_evolution_.beforeEval(\n"
            << "        std::span<const grh_evolution::InputDesc>(kGrhEvolutionInputs, "
            << plan.inputs.size() << "u),\n"
            << "        std::span<const grh_evolution::StateDesc>(kGrhEvolutionStates, "
            << plan.states.size() << "u),\n"
            << "        [this](const grh_evolution::StateDesc& st, auto&& fn) {\n"
            << "            grhEvolutionVisitState(*this, st, fn);\n"
            << "        });\n"
            << "}\n\n"
            << "void " << prefix << "Impl::grh_evolution_after_eval()\n{\n"
            << "    grh_evolution_.afterEval(\n"
            << "        std::span<const grh_evolution::InputDesc>(kGrhEvolutionInputs, "
            << plan.inputs.size() << "u),\n"
            << "        std::span<const grh_evolution::StateDesc>(kGrhEvolutionStates, "
            << plan.states.size() << "u),\n"
            << "        [this](std::uint32_t idx) { return grhEvolutionReadInput(*this, idx); },\n"
            << "        [this](const grh_evolution::StateDesc& st, auto&& fn) {\n"
            << "            grhEvolutionVisitState(*this, st, fn);\n"
            << "        });\n"
            << "}\n";
    }
}

void renderFunctions(std::ostream& out, const Skeleton& model, std::span<const ModelFunction> functions,
                     std::string_view internal, ProvenanceWriter* provenance)
{
    out << "#include \"" << internal << "\"\n";
    const auto prefix = model.className + "::Impl::";
    std::size_t physicalLine = 2;
    // Local call operators do not inherit their enclosing function's section.
    if (!functions.empty() && !functions.front().cold && functions.front().cacheGroup) {
        const auto group = functions.front().cacheGroup;
        out << "#if defined(__ELF__) && defined(__GNUC__)\n"
               "#define GRHSIM_LAMBDA_TEXT __attribute__((section(\".text.grhsim." << group << "\")))\n"
               "#define GRHSIM_LAMBDA_FRONT GRHSIM_GROUP_TEXT(" << group << ")\n"
               "#endif\n";
        physicalLine += 4;
    }
    out << "#ifndef GRHSIM_LAMBDA_TEXT\n#define GRHSIM_LAMBDA_TEXT\n"
           "#define GRHSIM_LAMBDA_FRONT\n#endif\n";
    physicalLine += 4;
    for (const auto& function : functions) {
        out << '\n';
        if (!provenance) {
            if (!function.tableDefinition.empty()) out << function.tableDefinition << '\n';
            writeSignature(out, function, prefix);
            out << "\n{\n";
            for (const auto& statement : function.statements) indent(out, statement.code);
            out << "}\n";
            continue;
        }

        ++physicalLine;
        provenance->resetFunction();
        const auto signatureOrigin = function.entryOrigin.get();
        const auto mark = [&](CppPurpose purpose, const CppOrigin* origin) {
            ++physicalLine;
            return provenance->mark(out, purpose, origin, physicalLine);
        };
        const auto signature = mark(CppPurpose::Call, signatureOrigin);
        *provenance->functions << function.name << '\t' << physicalLine << '\t' << signature << '\n';
        writeSignature(out, function, prefix);
        out << "\n";
        ++physicalLine;
        mark(CppPurpose::Call, signatureOrigin);
        out << "{\n";
        ++physicalLine;
        for (const auto& statement : function.statements) {
            auto code = std::string_view(statement.code);
            auto origin = statement.origin.get();
            auto kind = provenance->kind(origin);
            auto site = statement.sites.begin();
            for (std::size_t offset = 0; !code.empty(); ++offset) {
                if (site != statement.sites.end() && site->line == offset) {
                    origin = site->origin.get();
                    kind = provenance->kind(origin);
                    ++site;
                }
                const auto newline = code.find('\n');
                const auto line = code.substr(0, newline);
                if (!line.empty()) {
                    const auto label = line.find("case ");
                    const auto call = line.find(": compute_node_");
                    const bool dispatchCase = label != std::string_view::npos &&
                        call != std::string_view::npos && line.ends_with("); break;");
                    mark(dispatchCase ? CppPurpose::Dispatch :
                         linePurpose(line, function.name, kind, origin && !origin->synthetic,
                                     origin && origin->node != partition::noNode), origin);
                    out << "    " << line;
                }
                out << '\n';
                ++physicalLine;
                if (newline == std::string_view::npos) break;
                code.remove_prefix(newline + 1);
            }
        }
        mark(CppPurpose::Call, signatureOrigin);
        out << "}\n";
        ++physicalLine;
    }
}

void renderTableHeader(std::ostream& out, std::span<const ModelTable> tables)
{
    out << "// Generated by grhsim-emit.\n#pragma once\n\n"
        << "#include <cstddef>\n\n";
    if (std::ranges::any_of(tables, &ModelTable::backdoorShard)) out << "#include <cstdint>\n\n";
    for (const auto& table : tables)
        out << "extern const " << (table.backdoorShard ? "std::uint32_t " : "std::size_t ")
            << table.name << '[' << table.entries.size() << "];\n";
}

void renderTables(std::ostream& out, std::string_view header, std::span<const ModelTable> tables)
{
    out << "#include \"" << header << "\"\n";
    for (const auto& table : tables) {
        out << "\nconstinit const " << (table.backdoorShard ? "std::uint32_t " : "std::size_t ")
            << table.name << '[' << table.entries.size() << "] = {\n";
        constexpr std::size_t rowSize = 12;
        for (std::size_t i = 0; i < table.entries.size(); ++i) {
            if (i % rowSize == 0) out << "    ";
            out << table.entries[i];
            if (table.entries[i] > std::numeric_limits<long long>::max()) out << "ULL";
            out << ',';
            out << (i % rowSize == rowSize - 1 || i + 1 == table.entries.size() ? '\n' : ' ');
        }
        out << "};\n";
    }
}

void renderMakefile(std::ostream& out, std::string_view archive, std::span<const File> headers,
                    std::span<const File> sources, const Skeleton& model)
{
    const bool parallel = model.simThreads > 1;
    out << "# Generated by grhsim-emit.\n"
        << "ifneq ($(filter default undefined,$(origin CXX)),)\nCXX := clang++\nendif\n"
        << "CXXFLAGS ?= -std=c++20 -O1 -Wno-psabi" << (parallel ? " -pthread" : "") << "\nAR ?= ar\n"
        << "SOURCES :=";
    for (const auto& file : sources)
        out << " \\\n    " << file.path;
    out << "\nOBJECTS := $(SOURCES:.cpp=.o)\n"
        << "ARCHIVE := " << archive << '\n'
        << "INTERNAL_HEADER := " << headers[2].path << "\n"
        << "HEADERS :=";
    for (const auto& header : headers)
        out << ' ' << header.path;
    out << "\n\n"
        << ".DEFAULT_GOAL := all\n"
        << ".PHONY: all clean grhsim-bounded-build\n"
        << ".SECONDEXPANSION:\n"
        << "grhsim_unlimited = $(if $(filter --jobserver%,$(MAKEFLAGS)),,$(filter -j,$(MAKEFLAGS)))\n"
        << "all: $$(if $$(grhsim_unlimited),grhsim-bounded-build,$$(ARCHIVE))\n\n"
        << "grhsim-bounded-build:\n"
        << "\t+$(MAKE) -j$$(nproc 2>/dev/null || echo 4) $(ARCHIVE)\n\n";
    if (model.functionGroups.size() >= 32)
        out << "GRHSIM_MODEL_PCH ?= $(if $(findstring clang++,$(CXX)),1,0)\n";
    std::vector<std::size_t> priority;
    for (std::size_t index = 0; index < model.functionGroups.size(); ++index)
        if (model.functionGroups[index].compileWeight) priority.push_back(index);
    std::stable_sort(priority.begin(), priority.end(), [&](auto left, auto right) {
        return model.functionGroups[left].compileWeight > model.functionGroups[right].compileWeight;
    });
    out << "$(ARCHIVE):";
    for (const auto index : priority)
        out << ' ' << std::filesystem::path(sources[index].path).replace_extension(".o").string();
    out << " $(OBJECTS) Makefile\n"
        << "\trm -f $@.tmp\n\t$(AR) rcs $@.tmp $(OBJECTS)\n\tmv $@.tmp $@\n\n"
        << "# Clang can share the internal declarations across the function TUs.\n"
        << "ifeq ($(GRHSIM_MODEL_PCH),1)\n"
        << "PCH := $(INTERNAL_HEADER).pch\n"
        << "MODEL_STEM := $(patsubst %_internal.hpp,%,$(INTERNAL_HEADER))\n"
        << "PCH_OBJECTS := $(filter $(MODEL_STEM)_tu%.o $(MODEL_STEM)_api.o,$(OBJECTS))\n"
        << "$(PCH): $(INTERNAL_HEADER) $(HEADERS) Makefile\n"
        << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) -x c++-header $< -o $@.tmp\n"
        << "\tmv $@.tmp $@\n\n"
        << "$(PCH_OBJECTS): %.o: %.cpp $(PCH)\n"
        << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) -include-pch $(PCH) -c $< -o $@\n"
        << "endif\n\n"
        << "%.o: %.cpp $(HEADERS)\n"
        << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@\n\n"
        << "clean:\n\trm -f $(OBJECTS) $(ARCHIVE) $(ARCHIVE).tmp\n";
    out << "\trm -f $(INTERNAL_HEADER).pch $(INTERNAL_HEADER).pch.tmp\n";
}

std::uint64_t renderBackdoorIndex(std::ostream& out, const BackdoorPlan& plan)
{
    std::uint64_t hash = UINT64_C(14695981039346656037);
    const auto write = [&](std::string_view line) {
        out << line;
        for (const unsigned char byte : line) hash = (hash ^ byte) * UINT64_C(1099511628211);
    };
    write("state_id\tgraph\tpath\toperation_id\tvalue_kind\tlogic_domain\tvalue_width\tleaf_width\t"
          "signed\tshape\telement_count\twords_per_leaf\ttotal_words\n");
    std::ostringstream row;
    for (std::size_t id = 0; id < plan.states.size(); ++id) {
        const auto& state = plan.states[id];
        const auto& type = state.type;
        row.str({});
        row << id << '\t';
        writeField(row, plan.graph);
        row << '\t';
        writeField(row, state.path);
        row << "\to" << state.declaration.index << '.' << state.declaration.generation
            << '\t' << core::toString(type.kind) << '\t';
        if (type.kind == core::ValueType::Logic) {
            const auto width = static_cast<std::size_t>(type.leafWidth());
            const auto count = type.width / width;
            const auto words = (width + 63) / 64;
            row << "2state\t" << type.width << '\t' << width << '\t' << type.isSigned << "\t[";
            for (std::size_t i = 0; i < type.shape.size(); ++i) {
                if (i) row << ',';
                row << type.shape[i];
            }
            row << "]\t" << count << '\t' << words << '\t' << count * words << '\n';
        } else {
            row << (type.kind == core::ValueType::Real ? "na\t64\t64" : "na\tvariable\tvariable")
                << "\tna\t[]\t1\tna\tna\n";
        }
        write(row.view());
    }
    return hash;
}

void renderManifest(std::ostream& out, const Skeleton& model, std::string_view archive,
                    std::span<const File> headers, std::span<const File> sources, std::uint64_t indexHash)
{
    std::size_t lines = 0;
    std::size_t bytes = 0;
    const auto count = [&](const File& file) {
        lines += file.lines;
        bytes += file.bytes;
    };
    for (const auto& header : headers) count(header);
    out << "{\n  \"schema\": \"grhsim-emit-model-v1\",\n"
        << "  \"header\": \"" << headers[0].path << "\",\n"
        << "  \"runtime_header\": \"" << headers[1].path << "\",\n"
        << "  \"internal_header\": \"" << headers[2].path << "\",\n"
        << "  \"table_header\": \"" << headers[3].path << "\",\n"
        << "  \"archive\": \"" << archive << "\",\n"
        << "  \"class\": \"" << model.className << "\",\n";
    if (model.simThreads > 1)
        out << "  \"sim_threads\": " << model.simThreads << ",\n"
            << "  \"cache_groups\": " << model.cacheGroups << ",\n"
            << "  \"group_cores\": " << model.simThreads / model.cacheGroups << ",\n";
    if (model.eventTwoLayer)
        out << "  \"partition_mode\": \"event-two-layer\",\n";
    out << "  \"sources\": [";
    bool first = true;
    for (const auto& file : sources) {
        if (!first) out << ',';
        first = false;
        out << "\n    \"" << file.path << '"';
        count(file);
    }
    out << "\n  ],\n";
    if (model.preciseRoundContinuation) out
        << "  \"compute_publications\": {\n"
        << "    \"forward_sites\": " << model.publications.forwardSites << ",\n"
        << "    \"backward_sites\": " << model.publications.backwardSites << ",\n"
        << "    \"forward_targets\": " << model.publications.forwardTargets << ",\n"
        << "    \"backward_targets\": " << model.publications.backwardTargets << ",\n"
        << "    \"event_resample_sites\": " << model.publications.eventResampleSites << ",\n"
        << "    \"backward_state_sites\": " << model.publications.backwardStateSites << ",\n"
        << "    \"reactivate_sites\": " << model.publications.reactivateSites << "\n  },\n";
    if (model.provenanceGraph) out
        << "  \"provenance_file\": \"" << provenanceFile << "\",\n"
        << "  \"provenance_map\": \"provenance.tsv\",\n"
        << "  \"provenance_sites\": \"provenance\",\n"
        << "  \"provenance_dispatch\": \"provenance-dispatch.tsv\",\n";
    if (model.sampleState) out
        << "  \"sample_objects\": \"sample-objects.tsv\",\n";
    if (model.evolution) out
        << "  \"evolution\": true,\n";
    if (model.backdoor) out
        << "  \"backdoor_index\": \"backdoor-index.tsv\",\n"
        << "  \"backdoor_schema\": \"grhsim-backdoor-v1\",\n"
        << "  \"backdoor_states\": " << model.backdoor->states.size() << ",\n"
        << "  \"backdoor_index_fnv1a64\": \"" << indexHash << "\",\n";
    out << "  \"cpp_lines\": " << lines << ",\n"
        << "  \"cpp_bytes\": " << bytes << ",\n"
        << "  \"cpp_files\": " << sources.size() + headers.size() << "\n}\n";
}

template<class Render>
void writeFile(const std::filesystem::path& directory, File& file, Render&& render, bool countLines = true)
{
    const auto path = directory / file.path;
    auto temporary = path;
    temporary += ".tmp";
    std::ofstream out(temporary, std::ios::binary);
    render(out);
    const auto size = out.tellp();
    out.close();
    if (!out || size < 0) throw std::runtime_error("Cannot write F54 model artifact " + path.string());
    file.bytes = static_cast<std::size_t>(size);

    if (countLines) {
        std::ifstream in(temporary, std::ios::binary);
        char buffer[65536];
        while (in.read(buffer, sizeof(buffer)) || in.gcount() != 0)
            file.lines += static_cast<std::size_t>(std::count(buffer, buffer + in.gcount(), '\n'));
        if (!in.eof()) throw std::runtime_error("Cannot count lines in F54 model artifact " + path.string());
    }
    std::filesystem::rename(temporary, path);
}

template<class Render>
void writeProvenanceFile(const std::filesystem::path& directory, std::string name, Render&& render)
{
    File file{std::move(name)};
    writeFile(directory, file, std::forward<Render>(render), false);
}

void writeDictionaries(const std::filesystem::path& directory, std::span<UnitProvenance> units)
{
    Dictionary<FirrtlSource, SourceHash> sources;
    Dictionary<SourceSet, SetHash> sets;
    // TU order, then first occurrence within the TU, defines dictionary IDs.
    // Workers can assign virtual lines and write sites without shared interning.
    for (auto& unit : units) {
        std::vector<ProvenanceId> sourceIds{0};
        for (const auto* source : unit.sources.entries()) sourceIds.push_back(sources.intern(*source));
        unit.sources = {};
        std::vector<ProvenanceId> setIds{0};
        for (const auto* local : unit.sets.entries()) {
            auto global = *local;
            for (auto& source : global.sources) source = sourceIds[source];
            setIds.push_back(sets.intern(std::move(global)));
        }
        unit.sets = {};
        for (auto& line : unit.lines) line.set = setIds[line.set];
        for (auto& operation : unit.operations) operation.set = setIds[operation.set];
    }
    writeProvenanceFile(directory, "sources.tsv", [&](auto& out) {
        out << "source\tmodule\tinstance\tfir_file\tfir_line\tscala\n";
        ProvenanceId id = 0;
        for (const auto* source : sources.entries()) {
            out << ++id << '\t';
            writeField(out, source->module);
            out << '\t';
            writeField(out, source->instance);
            out << '\t';
            writeField(out, source->file);
            out << '\t' << source->line << '\t';
            writeField(out, source->scala);
            out << '\n';
        }
    });
    writeProvenanceFile(directory, "sets.tsv", [&](auto& out) {
        out << "set\ttruncated\tsources\n";
        ProvenanceId id = 0;
        for (const auto* set : sets.entries()) {
            out << ++id << '\t' << set->truncated << '\t';
            bool first = true;
            for (const auto source : set->sources) {
                if (!first) out << ',';
                first = false;
                out << source;
            }
            out << '\n';
        }
    });
}

} // namespace

void writeModel(const Skeleton& model, const std::filesystem::path& output, std::size_t threads)
{
    const auto archive = "lib" + model.fileStem + ".a";
    std::vector<File> headers{{model.fileStem + ".hpp"}, {model.fileStem + "_runtime.hpp"},
                              {model.fileStem + "_internal.hpp"}, {model.fileStem + "_tables.hpp"}};
    std::size_t samplingHeaderIdx = std::string::npos;
    if (model.sampleState) {
        samplingHeaderIdx = headers.size();
        headers.push_back({model.fileStem + "_sampling.hpp"});
    }
    std::size_t evolutionHeaderIdx = std::string::npos;
    if (model.evolution) {
        evolutionHeaderIdx = headers.size();
        headers.push_back({model.fileStem + "_evolution.hpp"});
    }
    const auto& header = headers[0].path;
    const auto& runtime = headers[1].path;
    const auto& internal = headers[2].path;
    const auto& tables = headers[3].path;
    const auto functionBatches = model.functionGroups.size();
    const auto tableBatches = model.tableGroups.size();

    std::filesystem::create_directories(output);
    writeFile(output, headers[0], [&](auto& out) { renderHeader(out, model); });
    writeFile(output, headers[1], [&](auto& out) {
        std::string headerText(runtimeHeaderFor(model));
        out << "#define GRHSIM_SIM_GROUPS " << model.cacheGroups << "\n";
        out << "#define GRHSIM_SIM_GROUP_CORES " << model.simThreads / model.cacheGroups << "\n";
        out << "#define GRHSIM_SIM_THREADS " << model.simThreads << "\n";
        out << "#define GRHSIM_HIER_ISLANDS "
            << (model.hierIslands ? model.hierIslands : model.cacheGroups) << "\n";
        out << "#define GRHSIM_HIER_ISLAND_LANES "
            << (model.hierIslandLanes ? model.hierIslandLanes : (model.simThreads / model.cacheGroups)) << "\n";
        const bool enableSparseCommit = std::ranges::any_of(model.privateMembers, [](const std::string& m) {
            return m.find("commit_state_") != std::string::npos;
        });
        out << "#define GRHSIM_ENABLE_SPARSE_COMMIT " << (enableSparseCommit ? 1 : 0) << "\n";
        if (model.cacheGroups > 1 || model.stateCut)
            out << "#if defined(__ELF__) && defined(__GNUC__)\n"
                   "#define GRHSIM_GROUP_TEXT(g) [[gnu::section(\".text.grhsim.\" #g)]]\n"
                   "#else\n#define GRHSIM_GROUP_TEXT(g)\n#endif\n";
        if (model.snapshot) headerText.insert(headerText.find("    void beginEval();"), snapshotRuntimeMethod);
        out << runtimeOptions << headerText << '\n' << progsynth::kProgsynthRuntimeHeader << '\n';
        if (model.packedLogic) out << '\n' << packedLogicText;
        if (model.logicDpi) out << '\n' << logicDpiHeader;
        if (model.waveform && core::generationFlag("deep-trace")) {
            constexpr auto pos = waveformRuntimeHeader.find("    struct Pool {");
            static_assert(pos != std::string_view::npos);
            out << waveformRuntimeHeader.substr(0, pos) << waveformNetMethods << waveformRuntimeHeader.substr(pos);
        } else if (model.waveform) out << waveformRuntimeHeader;
    });
    writeFile(output, headers[2], [&](auto& out) { renderInternal(out, model, header, runtime, tables); });
    writeFile(output, headers[3], [&](auto& out) { renderTableHeader(out, model.tables); });
    std::uint64_t indexHash = 0;
    if (model.backdoor) {
        File index{"backdoor-index.tsv"};
        writeFile(output, index, [&](auto& out) { indexHash = renderBackdoorIndex(out, *model.backdoor); }, false);
    }
    if (model.sampleState) {
        writeFile(output, headers[samplingHeaderIdx], [&](auto& out) { out << runtimeOptions << windowRuntimeText; });
        File objects{"sample-objects.tsv"};
        writeFile(output, objects, [&](auto& out) {
            out << "id\tclass\tbits\tleaf_bits\tkey\tname\treason\n";
            for (std::size_t id = 0; id < model.sampleObjects.size(); ++id) {
                const auto& object = model.sampleObjects[id];
                out << id << '\t' << object.category << '\t' << object.bits << '\t'
                    << object.leafBits << '\t' << object.key << '\t';
                writeField(out, object.name);
                out << '\t' << object.reason << '\n';
            }
        });
    }
    if (model.evolution) {
        writeFile(output, headers[evolutionHeaderIdx], [&](auto& out) {
            out << "// Generated by grhsim-emit.\n#pragma once\n" << evolutionRuntimeHeader;
        });
    }

    std::vector<File> sources(functionBatches + tableBatches + 2);
    const char* collection = core::generationOption("collect-evolution-db");
    const auto renderSource = [&](std::size_t i, ProvenanceWriter* provenance) {
        auto& source = sources[i];
        if (i < functionBatches) {
            const auto& group = model.functionGroups[i];
            source.path = model.fileStem + "_tu" + std::to_string(i) + ".cpp";
            writeFile(output, source, [&](auto& out) {
                renderFunctions(out, model, std::span(model.functions).subspan(group.first, group.count), internal, provenance);
            });
        } else if (i < functionBatches + tableBatches) {
            const auto batch = i - functionBatches;
            const auto& group = model.tableGroups[batch];
            source.path = model.fileStem + "_tables" + std::to_string(batch) + ".cpp";
            writeFile(output, source, [&](auto& out) {
                renderTables(out, tables, std::span(model.tables).subspan(group.first, group.count));
            });
        } else if (i == sources.size() - 2) {
            source.path = model.fileStem + "_runtime.cpp";
            writeFile(output, source, [&](auto& out) {
                out << "#include \"" << runtime << "\"\n"
                    << runtimeFor(model) << '\n'
                    << progsynth::kProgsynthRuntimeSource << '\n';
            });
        } else {
            source.path = model.fileStem + "_api.cpp";
            writeFile(output, source, [&](auto& out) { renderApi(out, model, internal, collection); });
        }
    };
    if (!model.provenanceGraph) {
        simplify::parallelFor(sources.size(), threads, [&](std::size_t i) { renderSource(i, nullptr); });
    } else {
        const auto directory = output / "provenance";
        std::filesystem::create_directory(directory);
        std::vector<UnitProvenance> units(functionBatches + 1);
        std::size_t nextLine = 1;
        for (std::size_t i = 0; i < functionBatches; ++i) {
            units[i].firstLine = provenanceId(nextLine);
            // Reserve disjoint ranges using the maximum number of marks.
            // Clang accepts positive virtual line numbers up to INT32_MAX.
            const auto& group = model.functionGroups[i];
            for (const auto& function : std::span(model.functions).subspan(group.first, group.count)) {
                nextLine += 3;
                for (const auto& statement : function.statements)
                    nextLine += 1 + std::ranges::count(statement.code, '\n');
            }
        }
        units.back().firstLine = provenanceId(nextLine);
        if (nextLine + model.computeProvenanceSlots.size() > std::numeric_limits<std::int32_t>::max())
            throw std::overflow_error("F54 virtual source exceeds the C++ line number limit");
        simplify::parallelFor(sources.size() + 1, threads, [&](std::size_t i) {
            if (i == sources.size()) {
                ProvenanceWriter writer(model, units.back());
                writeProvenanceFile(output, "provenance-dispatch.tsv", [&](auto& out) {
                    writer.writeDispatch(out, model.computeProvenanceSlots);
                });
            } else if (i < functionBatches) {
                const auto stem = std::to_string(i);
                ProvenanceWriter writer(model, units[i]);
                writeProvenanceFile(directory, stem + ".sites.bin", [&](auto& sites) {
                    writer.sites = &sites;
                    writeProvenanceFile(directory, stem + ".functions.tsv", [&](auto& functions) {
                        writer.functions = &functions;
                        functions << "function\tcpp_line\tline\n";
                        renderSource(i, &writer);
                    });
                });
            } else {
                renderSource(i, nullptr);
            }
        });
        writeDictionaries(directory, units);
        simplify::parallelFor(units.size(), threads, [&](std::size_t i) {
            const auto& unit = units[i];
            writeProvenanceFile(directory, std::to_string(i) + ".lines.tsv", [&](auto& out) {
                out << "line\tset\tpurpose\tsynthetic\tnode\tcpp_line\n";
                auto id = unit.firstLine;
                for (const auto& line : unit.lines) {
                    out << id++ << '\t' << line.set << '\t' << purposeName(line.purpose)
                        << '\t' << line.synthetic << '\t';
                    if (line.node) out << line.node - 1;
                    out << '\t' << line.cppLine << '\n';
                }
            });
            if (i < functionBatches) {
                writeProvenanceFile(directory, std::to_string(i) + ".operations.tsv", [&](auto& out) {
                    out << "line\trole\toperation\tkind\twidth\tset\n";
                    for (const auto& site : unit.operationSites) {
                        const auto& entry = unit.operations[site.operation];
                        const auto operation = entry.operation;
                        out << site.line << '\t' << site.role << '\t'
                            << operation.graph.index << ':' << operation.graph.generation << ':'
                            << operation.index << ':' << operation.generation << '\t'
                            << core::toString(entry.kind) << '\t' << entry.width << '\t' << entry.set << '\n';
                    }
                });
            }
        });
        writeProvenanceFile(directory, "units.tsv", [&](auto& out) {
            out << "unit\tcpp_file\n";
            for (std::size_t i = 0; i < functionBatches; ++i)
                out << i << '\t' << sources[i].path << '\n';
            out << functionBatches << '\t' << '\n';
        });
        writeProvenanceFile(output, "provenance.tsv", [](auto& out) { out << "schema\tgrhsim-emit-compact-v1\n"; });
        writeProvenanceFile(output, std::string(provenanceFile), [](auto& out) {
            out << "; Virtual line IDs resolve through provenance.tsv.\n";
        });
    }

    File makefile{"Makefile"};
    writeFile(output, makefile, [&](auto& out) { renderMakefile(out, archive, headers, sources, model); });
    File manifest{"manifest.json"};
    writeFile(output, manifest, [&](auto& out) { renderManifest(out, model, archive, headers, sources, indexHash); });
}

} // namespace wolvrix::lib::transform::emit
