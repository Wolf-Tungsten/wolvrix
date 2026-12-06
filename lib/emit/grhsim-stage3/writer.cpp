#include "emit/grhsim-stage3/writer.hpp"

#include "runtime_text.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-stage1/stage1.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace wolvrix::lib::transform::stage3 {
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

using core::detail::FirrtlProvenance;
using core::detail::FirrtlSource;

constexpr std::string_view provenanceFile = "f54_provenance.fir";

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
    if (has("f54_active_mask_") || has("activateBackward") || has("activateValue(") ||
        has("activateState(") || has("countActive(") || has("setActive(") || has("active_") ||
        has("activeWord")) {
        if (has("|=") || has("activate") || has("Active(") || has(".fill("))
            return CppPurpose::Activity;
    }
    if (has("f54_value_changed_") || has("f54_state_changed_"))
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
    if (destination.find("f54_load_") != std::string_view::npos && destination.size() < text.size())
        return CppPurpose::PersistentLoad;
    if (dialect::grhsim::isWriter(kind)) {
        if (has("!=") && (has("next") || has("cell"))) return CppPurpose::StateWrite;
        if (has("stateDiffers") || has("write_changed") || has("perf_.touched"))
            return CppPurpose::StateWrite;
        if (text.starts_with("if (") || text.starts_with("for (") || has("f54_write_enabled_"))
            return CppPurpose::StateGuard;
        if (has("cell") || has("row[")) return CppPurpose::ArrayMemory;
        return CppPurpose::StateWrite;
    }
    if (stage2::isCall(kind)) return CppPurpose::Call;
    if (kind == grh::sliceArray || kind == grh::registerReadArrayPort ||
        kind == grh::combArrayUpdate || kind == grh::arrayCreate || has("f54_runtime::readmem("))
        return CppPurpose::ArrayMemory;
    if (kind == grh::registerReadPort || kind == grh::latchReadPort)
        return CppPurpose::PersistentLoad;
    if (has("next !=") || has("std::equal(") || has(" = next;") || has("std::copy(next") ||
        has("model_.io_"))
        return CppPurpose::Boundary;
    if (kind == grh::assign && has("f54_storage_")) return CppPurpose::PersistentLoad;
    if (kind == sim::edgeDetect || function.starts_with("p_compute") ||
        (!hasOperation && (hasNode || function.starts_with("compute_word_") || function == "eval")))
        return CppPurpose::Dispatch;
    if (hasOperation) return CppPurpose::Operation;
    return CppPurpose::Other;
}

struct ProvenanceLocation {
    std::string_view cppFile;
    std::size_t cppLine;
    std::size_t baselineLine;
    std::string_view function;
};

class ProvenanceWriter {
public:
    ProvenanceWriter(const Skeleton& model, std::ostream& sources, std::ostream& sites, std::ostream& dispatch)
        : graph_(*model.provenanceGraph), nodes_(model.nodeProvenance), sources_(sources), sites_(sites),
          dispatch_(dispatch)
    {
        for (const auto& entry : graph_.owner().graphs())
            graphs_.emplace(entry.second->id().index, entry.second.get());
        sources_ << "line\tmodule\tinstance\tfir_file\tfir_line\tscala\tpurpose\tsynthetic\t"
                    "sources\ttruncated\tcpp_file\tcpp_line\tnode\n";
        sites_ << "line\tcpp_file\tcpp_line\tbaseline_line\tfunction\tnode\tsources\ttruncated\n";
        dispatch_ << "function\tslot\tnode\tline\tsources\n";
    }

    void mark(std::ostream& out, CppPurpose purpose, const CppOrigin* origin,
              const ProvenanceLocation& location)
    {
        const auto& provenance = lookup(origin);
        const bool synthetic = !origin || origin->synthetic || provenance.synthetic;
        const auto node = origin ? origin->node : stage2::noNode;
        const auto id = lineId(purpose, provenance, synthetic, location, node);
        out << "#line " << id << " \"" << provenanceFile << "\"\n";
        sites_ << id << '\t' << location.cppFile << '\t' << location.cppLine << '\t'
               << location.baselineLine << '\t' << location.function << '\t';
        if (node != stage2::noNode) sites_ << node;
        sites_ << '\t';
        writeContributors(sites_, provenance);
        sites_ << '\t' << provenance.truncated << '\n';
    }

    void writeDispatch(std::span<const stage2::NodeId> computeSlots)
    {
        for (std::size_t position = 0; position < computeSlots.size(); ++position) {
            const auto node = computeSlots[position];
            const auto name = "compute_word_" + std::to_string(position / activityWordBits);
            const auto& provenance = nodes_[node];
            const auto id = lineId(CppPurpose::Dispatch, provenance, true, {"", 0, 0, name}, node);
            dispatch_ << name << '\t' << position % activityWordBits << '\t' << node << '\t' << id << '\t';
            writeContributors(dispatch_, provenance);
            dispatch_ << '\n';
        }
    }

    core::OperationKind kind(const CppOrigin* origin) const
    {
        return origin && !origin->synthetic && origin->operation
            ? owningGraph(origin->operation.graph).opKind(origin->operation) : core::OperationKind{};
    }

    void resetFunction() { cache_.clear(); }
    std::size_t sourceCount() const { return lines_.size(); }

private:
    std::size_t lineId(CppPurpose purpose, const FirrtlProvenance& provenance, bool synthetic,
                       const ProvenanceLocation& location, stage2::NodeId node)
    {
        // Shared generated code has no FIRRTL statement. Preserve its purpose
        // without charging an arbitrary instance for a shared operation.
        static const FirrtlSource shared{"", "[synthetic]", "", 0, ""};
        const auto& source = provenance.sources.empty() ? shared : provenance.sources.front();
        // Only multi-source records need extra strings as map keys. Single-source
        // records already have the complete source key stored below.
        std::string contributors;
        if (provenance.sources.size() > 1) {
            std::ostringstream encoded;
            writeContributors(encoded, provenance);
            contributors = std::move(encoded).str();
        }
        auto keyNode = stage2::noNode;
        if (node != stage2::noNode && (purpose == CppPurpose::Dispatch || purpose == CppPurpose::Call))
            keyNode = node;
        auto key = std::tuple{std::string_view(source.module), std::string_view(source.instance),
                              std::string_view(source.file), source.line, purpose, synthetic,
                              std::string_view(contributors), provenance.truncated, keyNode};
        const auto result = lines_.find(key);
        return result != lines_.end() ? result->second :
            assignId(key, provenance, source, purpose, synthetic, location, node);
    }

    struct Key {
        std::string module, instance, file;
        std::uint32_t line;
        CppPurpose purpose;
        bool synthetic;
        std::string contributors;
        std::uint64_t truncated;
        stage2::NodeId node;

        auto tuple() const { return std::tie(module, instance, file, line, purpose, synthetic,
                                             contributors, truncated, node); }
    };
    using KeyView = std::tuple<std::string_view, std::string_view, std::string_view,
                               std::uint32_t, CppPurpose, bool, std::string_view,
                               std::uint64_t, stage2::NodeId>;
    struct KeyLess {
        using is_transparent = void;
        bool operator()(const Key& left, const Key& right) const { return left.tuple() < right.tuple(); }
        bool operator()(const Key& left, const KeyView& right) const { return left.tuple() < right; }
        bool operator()(const KeyView& left, const Key& right) const { return left < right.tuple(); }
    };

    const core::Graph& owningGraph(core::GraphId id) const
    {
        if (id == graph_.id()) return graph_;
        const auto found = graphs_.find(id.index);
        if (found == graphs_.end() || found->second->id() != id)
            throw std::invalid_argument("Missing C++ provenance source graph");
        return *found->second;
    }

    const FirrtlProvenance& lookup(const CppOrigin* origin)
    {
        static const FirrtlProvenance shared;
        if (!origin) return shared;
        if (!origin->operation && !origin->servedValue)
            return origin->node == stage2::noNode ? shared : nodes_[origin->node];
        const auto [found, inserted] = cache_.try_emplace(origin);
        if (inserted) {
            auto& value = found->second;
            if (origin->servedValue)
                value = core::detail::firrtlValueProvenance(owningGraph(origin->servedValue.graph), origin->servedValue);
            else
                value = core::detail::firrtlProvenance(owningGraph(origin->operation.graph), origin->operation);
            for (const auto operation : origin->additionalOperations) {
                auto extra = core::detail::firrtlProvenance(owningGraph(operation.graph), operation);
                value.truncated += extra.truncated;
                value.sources.insert(value.sources.end(), std::make_move_iterator(extra.sources.begin()),
                                     std::make_move_iterator(extra.sources.end()));
            }
            if (!origin->additionalOperations.empty()) {
                // A table loop or a shared load serves all contributors
                // still available in the IR. Each incoming operation already
                // carries the truncation incurred by earlier passes.
                const auto order = [](const FirrtlSource& source) {
                    return std::tie(source.file, source.line, source.instance, source.module, source.scala);
                };
                std::ranges::sort(value.sources, {}, order);
                auto duplicates = std::ranges::unique(value.sources);
                value.sources.erase(duplicates.begin(), duplicates.end());
            }
        }
        return found->second;
    }

    static void writeContributors(std::ostream& out, const FirrtlProvenance& provenance)
    {
        bool first = true;
        for (const auto& contributor : provenance.sources) {
            if (!first) out << '|';
            first = false;
            writeField(out, contributor.module);
            out << '@';
            writeField(out, contributor.instance);
            out << '@';
            writeField(out, contributor.file);
            out << '@' << contributor.line;
        }
    }

    std::size_t assignId(const KeyView& key, const FirrtlProvenance& provenance, const FirrtlSource& source,
                         CppPurpose purpose, bool synthetic, const ProvenanceLocation& location,
                         std::size_t node)
    {
        const auto id = lines_.size() + 1;
        const auto& [module, instance, file, line, use, generated, contributors, truncated, keyNode] = key;
        lines_.emplace(Key{std::string(module), std::string(instance), std::string(file), line, use,
                           generated, std::string(contributors), truncated, keyNode}, id);
        sources_ << id << '\t';
        writeField(sources_, source.module);
        sources_ << '\t';
        writeField(sources_, source.instance);
        sources_ << '\t';
        writeField(sources_, source.file);
        sources_ << '\t' << source.line << '\t';
        writeField(sources_, source.scala);
        sources_ << '\t' << purposeName(purpose) << '\t' << synthetic << '\t';
        writeContributors(sources_, provenance);
        sources_ << '\t' << provenance.truncated << '\t' << location.cppFile << '\t' << location.cppLine << '\t';
        if (node != stage2::noNode) sources_ << node;
        sources_ << '\n';
        return id;
    }

    const core::Graph& graph_;
    std::span<const FirrtlProvenance> nodes_;
    std::unordered_map<std::uint32_t, const core::Graph*> graphs_;
    std::ostream& sources_;
    std::ostream& sites_;
    std::ostream& dispatch_;
    std::map<Key, std::size_t, KeyLess> lines_;
    std::unordered_map<const CppOrigin*, FirrtlProvenance> cache_;
};

void writeSignature(std::ostream& out, const ModelFunction& function, std::string_view prefix = {},
                    bool qualifiedResult = true)
{
    auto result = std::string_view(function.result);
    if (!qualifiedResult && result.ends_with("::PerfCounters"))
        result = "PerfCounters";
    out << result << ' ' << prefix << function.name << '('
        << function.parameters << ')' << function.qualifiers;
}

void renderHeader(std::ostream& out, const Skeleton& model)
{
    out << "// Generated by grhsim-stage3-emit.\n#pragma once\n\n"
        << "#include <array>\n#include <cstdint>\n#include <cstdio>\n"
        << "#include <memory>\n#include <string>\n\n";
    if (model.maxNativeWidth > 64)
        out << "#if !defined(__BITINT_MAXWIDTH__) || __BITINT_MAXWIDTH__ < "
            << model.maxNativeWidth << "\n"
            << "#error \"event-staged model requires _BitInt support up to "
            << model.maxNativeWidth << " bits\"\n#endif\n\n";
    if (model.usesLargeBits)
        out << "#include \"" << model.fileStem << "_large_bits.hpp\"\n\n";
    out << "class " << model.className << " {\npublic:\n";
    for (const auto& declaration : model.publicMembers)
        indent(out, declaration);
    for (const auto& function : model.functions) {
        if (!function.isPublic) continue;
        out << "    ";
        writeSignature(out, function);
        out << ";\n";
    }
    out << "\nprivate:\n    struct Impl;\n    std::unique_ptr<Impl> impl_;\n};\n";
}

void renderInternal(std::ostream& out, const Skeleton& model, std::string_view header,
                    std::string_view runtime, std::string_view tables)
{
    out << "// Generated by grhsim-stage3-emit.\n#pragma once\n\n"
        << "#include \"" << header << "\"\n#include \"" << runtime << "\"\n"
        << "#include \"" << tables << "\"\n\n"
        << "#include <algorithm>\n#include <array>\n#include <bitset>\n"
        << "#include <cstddef>\n#include <cstdint>\n#include <cstdio>\n#include <limits>\n"
        << "#include <span>\n#include <stdexcept>\n#include <string_view>\n#include <utility>\n";
    if (model.activityDrivenOutputs) out << "#include <bit>\n";
    if (model.dynamicCounts) out << "#include <string>\n";
    out << '\n';

    for (const auto& declaration : model.declarations)
        out << declaration << '\n';
    if (!model.declarations.empty()) out << '\n';

    out << "struct " << model.className << "::Impl {\n"
        << "    " << model.className << "& model_;\n";
    for (const auto& declaration : model.privateMembers)
        indent(out, declaration);
    for (const auto& function : model.functions) {
        out << "    ";
        writeSignature(out, function, {}, false);
        out << ";\n";
    }
    out << "};\n";
}

void renderDynamicCounts(std::ostream& out, const Skeleton& model)
{
    const auto impl = model.className + "::Impl::";
    out << "\nstd::uint64_t " << impl << R"cpp(dynamicCountEnv(const char* key, std::uint64_t fallback)
{
    if (const auto* text = std::getenv(key)) {
        std::uint64_t result = 0;
        const std::string_view value(text);
        const auto end = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), end, result);
        if (parsed.ec == std::errc{} && parsed.ptr == end) return result;
    }
    return fallback;
}

std::string )cpp" << impl << R"cpp(dynamicCountPath()
{
    if (const auto* path = std::getenv("WOLVRIX_F54_COUNTS_PATH")) return path;
    return {};
}

void )cpp" << impl << R"cpp(observeDynamicCounts()
{
    const auto stride = std::max(std::uint64_t{1}, f54_count_stride_);
    if (f54_count_path_.empty() || perf_.evalCount < f54_count_offset_) return;
    const auto evals = perf_.evalCount - f54_count_offset_;
    if (evals % stride != 0) return;
    const auto cycles = evals / stride;
    if (cycles == 0) saveDynamicCounts(".0.bin");
    if (cycles == 8000) saveDynamicCounts(".8000.bin");
    if (cycles == 24000) saveDynamicCounts(".24000.bin");
    if (cycles == 1 || cycles % 250 == 0) saveDynamicCounts(".latest.bin");
}

void )cpp" << impl << R"cpp(saveDynamicCounts(const char* suffix) const noexcept
{
    if (f54_count_path_.empty() || perf_.evalCount < f54_count_offset_) return;
    const auto stride = std::max(std::uint64_t{1}, f54_count_stride_);
    const auto evals = perf_.evalCount - f54_count_offset_;
    if (evals % stride != 0) return;
    const std::uint64_t header[] = {1, f54_count_exec_.size(), evals / stride,
        perf_.evalCount, perf_.totalRoundCount, f54_count_attempts_, f54_count_transitions_};
    try {
        const auto path = f54_count_path_ + suffix;
        const auto temporary = path + ".tmp";
        if (auto* stream = std::fopen(temporary.c_str(), "wb")) {
            const auto complete =
                std::fwrite(header, sizeof(header), 1, stream) == 1 &&
                std::fwrite(f54_count_exec_.data(), sizeof(std::uint64_t), f54_count_exec_.size(), stream)
                    == f54_count_exec_.size() &&
                std::fwrite(f54_count_changed_.data(), sizeof(std::uint64_t), f54_count_changed_.size(), stream)
                    == f54_count_changed_.size();
            const auto closed = std::fclose(stream) == 0;
            if (complete && closed && std::rename(temporary.c_str(), path.c_str()) == 0) return;
            std::remove(temporary.c_str());
        }
        std::fprintf(stderr, "Cannot write F54 dynamic counts %s\n", path.c_str());
    } catch (...) {
        std::fputs("Cannot prepare F54 dynamic count output\n", stderr);
    }
}
)cpp";
}

void renderApi(std::ostream& out, const Skeleton& model, std::string_view internal)
{
    out << "#include \"" << internal << "\"\n\n#include <new>\n";
    if (model.dynamicCounts) out << "#include <charconv>\n#include <cstdlib>\n";
    out << '\n';
    const auto prefix = model.className + "::";
    // Aggregate initialization avoids Clang's 16-bit constructor-initializer count.
    // Keeping allocation outside the aggregate initializer bounds optimization time.
    out << prefix << model.className << "()\n{\n"
        << "    const auto construct = [](void* storage, " << model.className
        << "& model) __attribute__((noinline)) {\n"
        << "        return ::new (storage) Impl{model};\n"
        << "    };\n"
        << "    constexpr auto alignment = std::align_val_t{alignof(Impl)};\n"
        << "    constexpr bool overAligned = alignof(Impl) > __STDCPP_DEFAULT_NEW_ALIGNMENT__;\n"
        << "    void* storage = overAligned\n"
        << "        ? ::operator new(sizeof(Impl), alignment)\n"
        << "        : ::operator new(sizeof(Impl));\n"
        << "    try {\n"
        << "        impl_.reset(construct(storage, *this));\n"
        << "    } catch (...) {\n"
        << "        if constexpr (overAligned) {\n"
        << "            ::operator delete(storage, alignment);\n"
        << "        } else {\n"
        << "            ::operator delete(storage);\n"
        << "        }\n"
        << "        throw;\n"
        << "    }\n}\n"
        << prefix << '~' << model.className << "()";
    if (model.dynamicCounts) {
        out << "\n{\n    impl_->saveDynamicCounts(\".latest.bin\");\n}\n";
        renderDynamicCounts(out, model);
    } else {
        out << " = default;\n";
    }
    for (const auto& function : model.functions) {
        if (!function.isPublic) continue;
        out << '\n';
        writeSignature(out, function, prefix);
        out << "\n{\n    ";
        if (function.result != "void") out << "return ";
        out << "impl_->" << function.name << '(' << function.arguments << ");\n}\n";
    }
}

void renderFunctions(std::ostream& out, const Skeleton& model, std::span<const ModelFunction> functions,
                     std::string_view internal, std::string_view cppFile, ProvenanceWriter* provenance)
{
    out << "#include \"" << internal << "\"\n";
    const auto prefix = model.className + "::Impl::";
    std::size_t baselineLine = 2;
    std::size_t physicalLine = 2;
    for (const auto& function : functions) {
        out << '\n';
        if (!provenance) {
            writeSignature(out, function, prefix);
            out << "\n{\n";
            for (const auto& statement : function.statements) indent(out, statement.code);
            out << "}\n";
            continue;
        }

        ++physicalLine;
        ++baselineLine;
        provenance->resetFunction();
        const auto signatureOrigin = function.entryOrigin.get();
        const auto mark = [&](CppPurpose purpose, const CppOrigin* origin) {
            ++physicalLine;
            provenance->mark(out, purpose, origin, {cppFile, physicalLine, baselineLine, function.name});
        };
        mark(CppPurpose::Call, signatureOrigin);
        writeSignature(out, function, prefix);
        out << "\n";
        ++physicalLine;
        ++baselineLine;
        mark(CppPurpose::Call, signatureOrigin);
        out << "{\n";
        ++physicalLine;
        ++baselineLine;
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
                    if (label != std::string_view::npos && call != std::string_view::npos &&
                        line.ends_with("); break;")) {
                        // The original dispatcher prints the label, call and
                        // break together. Keep a distinct location for each.
                        mark(CppPurpose::Dispatch, origin);
                        out << "    " << line.substr(0, call + 1) << '\n';
                        ++physicalLine;
                        mark(CppPurpose::Call, origin);
                        out << "            " << line.substr(call + 2, line.rfind(' ') - call - 2) << '\n';
                        ++physicalLine;
                        mark(CppPurpose::Dispatch, origin);
                        out << "            break;";
                    } else {
                        mark(linePurpose(line, function.name, kind, origin && !origin->synthetic,
                                         origin && origin->node != stage2::noNode), origin);
                        out << "    " << line;
                    }
                }
                out << '\n';
                ++physicalLine;
                ++baselineLine;
                if (newline == std::string_view::npos) break;
                code.remove_prefix(newline + 1);
            }
        }
        mark(CppPurpose::Call, signatureOrigin);
        out << "}\n";
        ++physicalLine;
        ++baselineLine;
    }
}

void renderTableHeader(std::ostream& out, std::span<const ModelTable> tables)
{
    out << "// Generated by grhsim-stage3-emit.\n#pragma once\n\n"
        << "#include <cstddef>\n\n";
    for (const auto& table : tables)
        out << "extern const std::size_t " << table.name << '[' << table.entries.size() << "];\n";
}

void renderTables(std::ostream& out, std::string_view header, std::span<const ModelTable> tables)
{
    out << "#include \"" << header << "\"\n";
    for (const auto& table : tables) {
        out << "\nconstinit const std::size_t " << table.name << '[' << table.entries.size() << "] = {\n";
        constexpr std::size_t rowSize = 12;
        for (std::size_t i = 0; i < table.entries.size(); ++i) {
            if (i % rowSize == 0) out << "    ";
            out << table.entries[i] << ',';
            out << (i % rowSize == rowSize - 1 || i + 1 == table.entries.size() ? '\n' : ' ');
        }
        out << "};\n";
    }
}

std::vector<std::span<const ModelTable>> tableGroups(const Skeleton& model)
{
    std::vector<std::span<const ModelTable>> groups;
    std::size_t base = 0;
    while (base < model.tables.size()) {
        std::size_t count = 0;
        std::size_t entries = 0;
        while (base + count < model.tables.size() && count < model.maxTuFunctions) {
            const auto next = model.tables[base + count].entries.size();
            if (next > model.maxTuTableEntries - entries) break;
            entries += next;
            ++count;
        }
        if (count == 0) throw std::logic_error("F54 table exceeds the translation-unit limit");
        groups.push_back(std::span(model.tables).subspan(base, count));
        base += count;
    }
    return groups;
}

std::vector<std::span<const ModelFunction>> functionGroups(const Skeleton& model)
{
    constexpr std::size_t sourceBudget = 512 * 1024;
    const auto functions = std::span(model.functions);
    std::vector<std::span<const ModelFunction>> groups;
    for (std::size_t base = 0; base < functions.size();) {
        std::size_t count = 0;
        std::size_t bytes = 0;
        while (base + count < functions.size() && count < model.maxTuFunctions) {
            const auto& function = functions[base + count];
            std::size_t next = 128 + function.name.size() + function.parameters.size();
            for (const auto& statement : function.statements) {
                next += statement.code.size() + 8;
                if (model.dispatch == ComputeDispatch::Straight) {
                    // Account for indentation in multi-line dispatch groups.
                    next += 4 * std::ranges::count(statement.code, '\n');
                }
            }
            if (count > 0 && bytes + next > sourceBudget) break;
            bytes += next;
            ++count;
        }
        groups.push_back(functions.subspan(base, count));
        base += count;
    }
    return groups;
}

void renderMakefile(std::ostream& out, std::string_view archive, std::span<const File> headers,
                    std::span<const File> sources)
{
    out << "# Generated by grhsim-stage3-emit.\n"
        << "ifneq ($(filter default undefined,$(origin CXX)),)\nCXX := clang++\nendif\n"
        << "CXXFLAGS ?= -std=c++20 -O1 -Wno-psabi\nAR ?= ar\n"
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
        << ".PHONY: all clean\n"
        << "all: $(ARCHIVE)\n\n"
        << "$(ARCHIVE): $(OBJECTS) Makefile\n"
        << "\trm -f $@.tmp\n\t$(AR) rcs $@.tmp $(OBJECTS)\n\tmv $@.tmp $@\n\n"
        << "# Clang can share the internal declarations across the function TUs.\n"
        << "ifeq ($(F54_MODEL_PCH),1)\n"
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

void renderManifest(std::ostream& out, const Skeleton& model, std::string_view archive,
                    std::span<const File> headers, std::span<const File> sources)
{
    std::size_t lines = 0;
    std::size_t bytes = 0;
    const auto count = [&](const File& file) {
        lines += file.lines;
        bytes += file.bytes;
    };
    for (const auto& header : headers) count(header);
    out << "{\n  \"schema\": \"f54-stage3-model-v1\",\n"
        << "  \"header\": \"" << headers[0].path << "\",\n"
        << "  \"runtime_header\": \"" << headers[1].path << "\",\n"
        << "  \"internal_header\": \"" << headers[2].path << "\",\n"
        << "  \"table_header\": \"" << headers[3].path << "\",\n"
        << "  \"archive\": \"" << archive << "\",\n"
        << "  \"class\": \"" << model.className << "\",\n"
        << "  \"sources\": [";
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
        << "    \"rearm_sites\": " << model.publications.rearmSites << "\n  },\n";
    if (model.provenanceGraph) out
        << "  \"provenance_file\": \"" << provenanceFile << "\",\n"
        << "  \"provenance_map\": \"provenance.tsv\",\n"
        << "  \"provenance_sites\": \"provenance-sites.tsv\",\n"
        << "  \"provenance_dispatch\": \"provenance-dispatch.tsv\",\n";
    out << "  \"cpp_lines\": " << lines << ",\n"
        << "  \"cpp_bytes\": " << bytes << ",\n"
        << "  \"cpp_files\": " << sources.size() + headers.size() << "\n}\n";
}

template<class Render>
void writeFile(const std::filesystem::path& directory, File& file, Render&& render)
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

    std::ifstream in(temporary, std::ios::binary);
    char buffer[65536];
    while (in.read(buffer, sizeof(buffer)) || in.gcount() != 0)
        file.lines += static_cast<std::size_t>(std::count(buffer, buffer + in.gcount(), '\n'));
    if (!in.eof()) throw std::runtime_error("Cannot count lines in F54 model artifact " + path.string());
    std::filesystem::rename(temporary, path);
}

} // namespace

void writeModel(const Skeleton& model, const std::filesystem::path& output, std::size_t threads)
{
    if (model.maxTuFunctions == 0 || model.maxTuTableEntries == 0)
        throw std::invalid_argument("F54 emit limits must be positive");
    const auto archive = "lib" + model.fileStem + ".a";
    std::vector<File> headers{{model.fileStem + ".hpp"}, {model.fileStem + "_runtime.hpp"},
                              {model.fileStem + "_internal.hpp"}, {model.fileStem + "_tables.hpp"}};
    if (model.usesLargeBits) headers.push_back({model.fileStem + "_large_bits.hpp"});
    const auto& header = headers[0].path;
    const auto& runtime = headers[1].path;
    const auto& internal = headers[2].path;
    const auto& tables = headers[3].path;
    const auto tableBatches = tableGroups(model);
    const auto functionGroupsBySize = functionGroups(model);
    const auto functionBatches = functionGroupsBySize.size();

    std::filesystem::create_directories(output);
    writeFile(output, headers[0], [&](auto& out) { renderHeader(out, model); });
    writeFile(output, headers[1], [&](auto& out) { out << runtimeHeader; });
    writeFile(output, headers[2], [&](auto& out) { renderInternal(out, model, header, runtime, tables); });
    writeFile(output, headers[3], [&](auto& out) { renderTableHeader(out, model.tables); });
    if (model.usesLargeBits)
        writeFile(output, headers[4], [&](auto& out) { out << largeBitsHeader; });

    std::vector<File> sources(functionBatches + tableBatches.size() + 2);
    const auto renderSource = [&](std::size_t i, ProvenanceWriter* provenance) {
        auto& source = sources[i];
        if (i < functionBatches) {
            source.path = model.fileStem + "_tu" + std::to_string(i) + ".cpp";
            writeFile(output, source, [&](auto& out) {
                renderFunctions(out, model, functionGroupsBySize[i], internal, source.path, provenance);
            });
        } else if (i < functionBatches + tableBatches.size()) {
            const auto batch = i - functionBatches;
            source.path = model.fileStem + "_tables" + std::to_string(batch) + ".cpp";
            writeFile(output, source, [&](auto& out) { renderTables(out, tables, tableBatches[batch]); });
        } else if (i == sources.size() - 2) {
            source.path = model.fileStem + "_runtime.cpp";
            writeFile(output, source, [&](auto& out) { out << "#include \"" << runtime << "\"\n" << runtimeSource; });
        } else {
            source.path = model.fileStem + "_api.cpp";
            writeFile(output, source, [&](auto& out) { renderApi(out, model, internal); });
        }
    };
    if (model.provenanceGraph) {
        File table{"provenance.tsv"};
        File sites{"provenance-sites.tsv"};
        File dispatch{"provenance-dispatch.tsv"};
        std::size_t rows = 0;
        writeFile(output, table, [&](auto& mappings) {
            writeFile(output, sites, [&](auto& locations) {
                writeFile(output, dispatch, [&](auto& targets) {
                    ProvenanceWriter writer(model, mappings, locations, targets);
                    for (std::size_t i = 0; i < functionBatches; ++i)
                        renderSource(i, &writer);
                    writer.writeDispatch(model.computeProvenanceSlots);
                    rows = writer.sourceCount();
                });
            });
        });
        File virtualSource{std::string(provenanceFile)};
        writeFile(output, virtualSource, [&](auto& out) {
            for (std::size_t line = 1; line <= rows; ++line)
                out << "; provenance.tsv row " << line << '\n';
        });
    }
    const auto remaining = model.provenanceGraph ? functionBatches : 0;
    stage1::parallelFor(sources.size() - remaining, threads,
                        [&](std::size_t i) { renderSource(i + remaining, nullptr); });

    File makefile{"Makefile"};
    writeFile(output, makefile, [&](auto& out) { renderMakefile(out, archive, headers, sources); });
    File manifest{"manifest.json"};
    writeFile(output, manifest, [&](auto& out) { renderManifest(out, model, archive, headers, sources); });
}

} // namespace wolvrix::lib::transform::stage3
