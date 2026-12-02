#include "emit/grhsim/cpu-st-cpp.hpp"
#include "dialect/grh/ops.hpp"

#include "function-writer.hpp"
#include "json-writer.hpp"
#include "../../transform/constant_index.hpp"
#include "emit/readmem.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "emit/grhsim/readable-store.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim/validation.hpp"
#include "transform/grhsim/commit-schedule.hpp"
#include "slang/numeric/SVInt.h"
#include "slang/text/Json.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <compare>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iomanip>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::emit {
namespace {
namespace sim = transform::grhsim;
using namespace grhsim_detail;
using core::OperationId;
using core::OperationKind;
using core::ValueId;
using core::LogicalType;
using transform::detail::boundedSimulationConstantIndex;
using Key = std::vector<std::string>;
constexpr std::string_view kCommittedState = "committed_state_value";
constexpr std::string_view kNextState = "next_state";
constexpr std::string_view kInputSnapshot = "input_port_last_sampled_value";
constexpr std::string_view kComputeBoundary = "compute_boundary_value";
constexpr std::string_view kEdgeHistory = "edge_last_sampled_level";
constexpr std::string_view kEdgeFire = "edge_fired_this_round";
constexpr std::string_view kSystemState = "system_state_value";

class EmitPhaseTiming {
public:
    explicit EmitPhaseTiming(const char* scope) : scope_(scope) {}
    bool enabled() const { return enabled_; }
    void mark(const char* phase, std::initializer_list<std::pair<const char*, std::size_t>> counts = {}) {
        if (!enabled_) return;
        uint64_t rss = 0, peak = 0;
        if (auto* status = std::fopen("/proc/self/status", "r")) {
            char line[256];
            unsigned long long value;
            while (std::fgets(line, sizeof(line), status)) {
                if (std::sscanf(line, "VmRSS: %llu kB", &value) == 1) rss = value;
                if (std::sscanf(line, "VmHWM: %llu kB", &value) == 1) peak = value;
            }
            std::fclose(status);
        }
        const auto now = std::chrono::steady_clock::now();
        const auto ms = [&](auto from) {
            return static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::milliseconds>(now - from).count());
        };
        std::fprintf(stderr, "[grhsim-cpu-st-cpp-phase] scope=%s phase=%s elapsed_ms=%llu total_ms=%llu rss_kib=%llu peak_rss_kib=%llu",
            scope_, phase, ms(previous_), ms(start_), static_cast<unsigned long long>(rss), static_cast<unsigned long long>(peak));
        for (const auto& [name, value] : counts) std::fprintf(stderr, " %s=%zu", name, value);
        std::fputc('\n', stderr);
        previous_ = now;
    }
private:
    const char* scope_;
    const bool enabled_ = std::getenv("WOLVRIX_SIMPLIFY_PHASE_TIMING") != nullptr;
    const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point previous_ = start_;
};

std::string identifier(std::string_view text) {
    std::string result;
    for (const unsigned char ch : text) result += std::isalnum(ch) || ch == '_' ? char(ch) : '_';
    if (result.empty() || std::isdigit(static_cast<unsigned char>(result.front()))) result.insert(0, "n_");
    return result;
}
std::string quote(std::string_view text) {
    std::ostringstream out; out << '"';
    for (const unsigned char ch : text) {
        if (ch == '\n') out << "\\n";
        else if (ch == '\r') out << "\\r";
        else if (ch == '\t') out << "\\t";
        else if (ch == '"' || ch == '\\') out << '\\' << char(ch);
        else if (ch < 32 || ch >= 127 || ch == '@') out << '\\' << std::oct << std::setw(3) << std::setfill('0') << unsigned(ch) << std::dec;
        else out << char(ch);
    }
    return out.str() + '"';
}
std::size_t option(const core::EmitOptions& options, std::string_view name, std::size_t fallback,
                   bool allowZero = false) {
    const auto found = options.attributes.find(name);
    if (found == options.attributes.end()) return fallback;
    std::size_t result = 0;
    const auto [end, error] = std::from_chars(found->second.data(), found->second.data() + found->second.size(), result);
    if (error != std::errc{} || end != found->second.data() + found->second.size() || (!allowZero && !result))
        throw std::invalid_argument("Invalid emit option " + std::string(name) + ": " + found->second);
    return result;
}
bool toggle(const core::EmitOptions& options, std::string_view name, bool fallback) {
    const auto found = options.attributes.find(name);
    if (found == options.attributes.end()) return fallback;
    if (found->second == "1" || found->second == "on") return true;
    if (found->second == "0" || found->second == "off") return false;
    throw std::invalid_argument("Invalid emit option " + std::string(name) + ": " + found->second);
}
std::vector<bool> selectIndices(const core::EmitOptions& options, std::string_view name, std::size_t count,
                                bool allowAll = false) {
    const auto option = options.attributes.find(name);
    if (option == options.attributes.end() || option->second.empty()) return {};
    if (allowAll && option->second == "all") return std::vector<bool>(count, true);
    std::vector<bool> selected(count);
    const auto invalid = [&] {
        return std::invalid_argument("Invalid emit option " + std::string(name) + ": " + option->second);
    };
    const auto parse = [&](std::string_view text) {
        std::size_t index = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), index);
        if (error != std::errc{} || end != text.data() + text.size() || index >= count) throw invalid();
        return index;
    };
    std::string_view remaining = option->second;
    for (;;) {
        const auto comma = remaining.find(',');
        const auto token = remaining.substr(0, comma);
        const auto dash = token.find('-');
        const auto first = parse(token.substr(0, dash));
        const auto last = dash == std::string_view::npos ? first : parse(token.substr(dash + 1));
        if (last < first) throw invalid();
        std::fill(selected.begin() + first, selected.begin() + last + 1, true);
        if (comma == std::string_view::npos) return selected;
        remaining.remove_prefix(comma + 1);
    }
}
std::string readableIdentifier(std::string_view text) {
    std::string result;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char ch : text) {
        hash = (hash ^ ch) * UINT64_C(1099511628211);
        const bool ascii = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
        if (ascii) result += static_cast<char>(ch);
        else if (!result.empty() && result.back() != '_') result += '_';
    }
    if (!result.empty() && result.back() == '_') result.pop_back();
    if (result.empty()) result = "anonymous";
    if (result.size() > 88) {
        std::ostringstream suffix; suffix << std::hex << hash;
        result = result.substr(0, 38) + "_" + result.substr(result.size() - 28) + "_h" + suffix.str();
    }
    return result;
}
struct OperationScope {
    OperationId& current;
    OperationId previous;
    OperationScope(OperationId& current, OperationId op) : current(current), previous(current) { current = op; }
    ~OperationScope() { current = previous; }
};
struct CodeOrigin {
    std::vector<Code>& code;
    std::size_t first;
    std::string operation, comment;
    ~CodeOrigin() {
        if (code.size() > first) {
            const auto tag = [&](auto&& self, Code& statement) -> void {
                if (statement.sourceOperation.empty()) statement.sourceOperation = operation;
                for (auto& child : statement.body) self(self, child);
                for (auto& child : statement.alternative) self(self, child);
            };
            for (std::size_t i = first; i < code.size(); ++i) tag(tag, code[i]);
            code[first].comment = std::move(comment);
        }
    }
};
std::string unsignedType(int64_t width) {
    if (width > 64) return "unsigned _BitInt(" + std::to_string((width + 63) / 64 * 64) + ")";
    return "std::uint" + std::to_string(width <= 8 ? 8 : width <= 16 ? 16 : width <= 32 ? 32 : 64) + "_t";
}
std::string cppType(const LogicalType& type) {
    type.validate();
    if (type.kind == core::ValueType::String) return "std::string";
    if (type.kind == core::ValueType::Real) return "double";
    if (type.domain != core::LogicDomain::TwoState) throw std::invalid_argument("CPU supports only explicit TwoState Logic; run grh-to-grhsim with its 2state policy");
    const auto width = type.leafWidth();
    std::string result = width == 1 && !type.isSigned ? "bool" : unsignedType(width);
    if (width <= 64 && type.isSigned) result = "std::int" + std::to_string(width <= 8 ? 8 : width <= 16 ? 16 : width <= 32 ? 32 : 64) + "_t";
    for (auto it = type.shape.rbegin(); it != type.shape.rend(); ++it)
        result = "std::array<" + result + "," + std::to_string(*it) + ">";
    return result;
}
LogicalType scalarType(LogicalType type) { type.shape.clear(); return type; }
LogicalType leafType(LogicalType type) { type.width = type.leafWidth(); type.shape.clear(); return type; }
bool packedArrayImage(const LogicalType& type) {
    if (type.kind != core::ValueType::Logic || type.shape.empty()) return false;
    const auto width = type.leafWidth();
    return width == 8 || width == 16 || width == 32 || width % 64 == 0;
}
std::string mask(int64_t width) {
    if (width <= 64) {
        std::ostringstream out;
        out << "UINT64_C(0x" << std::hex << (width == 64 ? ~uint64_t{} : (uint64_t{1} << width) - 1) << ')';
        return out.str();
    }
    const int64_t container = (width + 63) / 64 * 64;
    return "((~(" + unsignedType(width) + ")0)>>" + std::to_string(container - width) + ")";
}
std::string clean(std::string text, const LogicalType& type) {
    if (type.kind != core::ValueType::Logic) return text;
    const auto scalar = scalarType(type);
    return "static_cast<" + cppType(scalar) + ">((static_cast<" + unsignedType(type.width) + ">(" + text + "))&" + mask(type.width) + ")";
}
std::string signedValue(const std::string& text, int64_t width) {
    // Sign interpretation is derived from the semantic width, never the host's padding.
    const auto container = width <= 64 ? 64 : (width + 63) / 64 * 64;
    const auto signedType = width <= 64 ? "std::int64_t" : "_BitInt(" + std::to_string(container) + ")";
    return "(static_cast<" + signedType + ">((static_cast<" + unsignedType(container) + ">(" + text + "))<<" +
        std::to_string(container - width) + ")>>" + std::to_string(container - width) + ")";
}
std::string convert(const std::string& text, const LogicalType& source, const LogicalType& target) {
    if (source.kind != core::ValueType::Logic || target.kind != core::ValueType::Logic) return text;
    return clean(source.isSigned && source.width < target.width ? signedValue(text, source.width) : text, target);
}
std::string row(const std::string& base, std::span<const int64_t> shape, std::string index) {
    std::string result = base;
    int64_t stride = 1;
    for (const auto size : shape) stride *= size;
    for (const auto size : shape) {
        stride /= size;
        result += "[(" + index + (stride > 1 ? "/" + std::to_string(stride) : "") + ")%" + std::to_string(size) + "]";
    }
    return result;
}
slang::SVInt bits(const std::string& text, int32_t width, bool sign) {
    slang::SVInt result;
    if (text == "'1") result = ~slang::SVInt(width, 0, sign);
    else if (text == "'0") result = slang::SVInt(width, 0, sign);
    else result = slang::SVInt::fromString(text);
    result.setSigned(sign); result = result.resize(width);
    if (result.hasUnknown()) throw std::invalid_argument("Unknown bits reached TwoState CPU literal: " + text);
    return result;
}
std::string literal(const slang::SVInt& value, const LogicalType& type) {
    const auto count = (type.width + 63) / 64;
    std::string result = "(" + unsignedType(type.width) + ")0";
    for (int64_t i = count; i-- > 0;) {
        std::ostringstream out; out << "UINT64_C(0x" << std::hex << value.getRawPtr()[i] << ')';
        if (i == count - 1) result = "((" + unsignedType(type.width) + ")" + out.str() + ")";
        else result = "((" + result + "<<64)|" + out.str() + ")";
    }
    return clean(result, scalarType(type));
}

class CpuStEmitContext {
public:
    CpuStEmitContext(const core::Graph& graph, const sim::CommitSchedule& schedule, const core::EmitOptions& options,
                     bool singleClock, std::string counterSnapshot = {})
        : graph_(graph), schedule_(schedule), options_(options), singleClock_(singleClock),
          maxLines_(option(options, "max-function-lines", 1024)),
          tuBytes_(option(options, "max-tu-bytes", 1024 * 1024)),
          maxRounds_(option(options, "max-round", 100000)),
          inlineSupernodes_(toggle(options, "inline-supernodes", true)),
          privateMuxRegionsEnabled_(toggle(options, "private-mux-regions", true)),
          nestedPrivateMuxRegions_(privateMuxRegionsEnabled_ && toggle(options, "nested-private-mux-regions", false)),
          fusePrivateMuxRegions_(privateMuxRegionsEnabled_ && toggle(options, "fuse-private-mux-regions", false)),
          compactBoundaries_(toggle(options, "compact-boundaries", true)),
          privateMuxThreshold_(option(options, "private-mux-threshold", 5, true)),
          guardComputeBatches_(toggle(options, "guard-compute-batches", false)),
          compactComputeDispatch_(singleClock && !inlineSupernodes_ &&
                                  toggle(options, "compact-compute-dispatch", false)),
          sparseComputeWords_(singleClock && !inlineSupernodes_ &&
                              toggle(options, "sparse-compute-words", false)),
          computeInlineMaxLines_(option(options, "compute-inline-max-lines", 24, true)),
          compactSupernodeExpressions_(singleClock && toggle(options, "compact-supernode-expressions", false)),
          prioritizeArrayWriters_(singleClock && toggle(options, "prioritize-array-writers", false)),
          alignArrayWriterChunks_(prioritizeArrayWriters_ && toggle(options, "align-array-writer-chunks", false)),
          inlineComputeSegmentBytes_(option(options, "inline-compute-segment-bytes", 0, true)),
          guardInlineComputeWords_(toggle(options, "guard-inline-compute-words", false)),
          shadowCommit_(!singleClock && toggle(options, "shadow-commit", true)),
          commitDirtyHints_(shadowCommit_ && toggle(options, "commit-dirty-hints", false)),
          branchlessPublications_(toggle(options, "branchless-publications", true)),
          inspectionArtifacts_(toggle(options, "inspection-artifacts", true)),
          splitSiblingMarking_(toggle(options, "split-sibling-marking", false)),
          hoistCommitWordEnable_(toggle(options, "hoist-commit-word-enable", false)),
          groupCommitEvents_(toggle(options, "group-commit-events", false)),
          unrollSiblingMarking_(toggle(options, "unroll-sibling-marking", false)),
          restoreConsumedSiblingBit_(toggle(options, "restore-consumed-sibling-bit", false)),
          preciseScalarShadows_(toggle(options, "precise-scalar-shadows", false)),
          guardWriteArguments_(toggle(options, "guard-write-arguments", false)),
          compactNextArrays_(singleClock && toggle(options, "compact-next-arrays", false)),
          smallNextArrayBytes_(compactNextArrays_ ? option(options, "small-next-array-bytes", 0, true) : 0),
          bitmapNextArrayRows_(compactNextArrays_ && toggle(options, "bitmap-next-array-rows", false)),
          groupScalarNext_(singleClock && toggle(options, "group-scalar-next", false)),
          prefix_("grhsim_" + identifier(graph.symbol())),
          class_("GrhSIM_" + identifier(graph.symbol())), counterSnapshot_(std::move(counterSnapshot)) {
        if (inlineComputeSegmentBytes_ && !inlineSupernodes_)
            throw std::invalid_argument("inline-compute-segment-bytes requires inline-supernodes");
        if (guardInlineComputeWords_ && !inlineComputeSegmentBytes_)
            throw std::invalid_argument("guard-inline-compute-words requires inline-compute-segment-bytes");
        phase("constructed");
    }

    std::vector<std::string> generate(const std::filesystem::path& staging);
private:
    const core::Graph& graph_;
    const sim::CommitSchedule& schedule_;
    const core::EmitOptions& options_;
    bool singleClock_;
    std::string rootClockSample_;
    ValueId startupResetPort_;
    std::vector<std::pair<OperationId, ValueId>> startupResetWrites_;
    std::vector<OperationId> nextStates_;
    std::unordered_map<OperationId, std::size_t, core::OperationIdHash> nextOrdinals_;
    std::vector<std::size_t> nextWriterCounts_;
    std::unordered_set<OperationId, core::OperationIdHash> splitNextStates_;
    std::vector<std::vector<OperationId>> sharedNextStates_;
    std::unordered_set<OperationId, core::OperationIdHash> rowNextStates_;
    std::unordered_set<OperationId, core::OperationIdHash> smallNextArrays_;
    std::unordered_set<OperationId, core::OperationIdHash> bitmapNextArrays_;
    std::unordered_set<OperationId, core::OperationIdHash> inPlaceNextArrays_;
    std::unordered_set<OperationId, core::OperationIdHash> arrayReadsOutsideCompute_;
    std::size_t wholeWriteNextArrays_ = 0;
    std::size_t constantArrayRowMarks_ = 0;
    std::string nextArrayRows(OperationId state) const {
        return fieldRef("next_array_rows", name(state));
    }
    std::unordered_map<OperationId, std::size_t, core::OperationIdHash> resetWakeOwners_;
    std::set<std::size_t> risingOwners_;
    static constexpr std::size_t scalarNextGroupSize = 8;
    struct ScalarNextSlot {
        std::size_t group;
        std::uint8_t mask;
    };
    std::vector<std::vector<OperationId>> scalarNextGroups_;
    std::unordered_map<OperationId, ScalarNextSlot, core::OperationIdHash> scalarNextSlots_;
    void planScalarNextGroups(const std::vector<std::size_t>& lastOwners);
    std::string scalarNextDirty(std::size_t group) const;
    std::string scalarNextChanged(OperationId state) const;
    void emitScalarNextCommit(std::vector<Code>& code, const std::vector<OperationId>& states);
    void buildScalarNextCommit(std::vector<Code>& code);
    void buildNextCommit();
    std::size_t maxLines_, tuBytes_, maxRounds_;
    bool inlineSupernodes_, privateMuxRegionsEnabled_, nestedPrivateMuxRegions_, fusePrivateMuxRegions_, compactBoundaries_;
    std::size_t privateMuxThreshold_;
    bool guardComputeBatches_;
    bool compactComputeDispatch_;
    bool sparseComputeWords_;
    std::size_t computeInlineMaxLines_;
    bool compactSupernodeExpressions_;
    bool prioritizeArrayWriters_, alignArrayWriterChunks_;
    std::size_t arrayWriterGroups_ = 0, groupedArrayWriters_ = 0;
    std::size_t guardedArrayWriterOperations_ = 0, alignedArrayWriterGroups_ = 0;
    std::size_t inlineComputeSegmentBytes_;
    bool guardInlineComputeWords_;
    bool shadowCommit_, commitDirtyHints_, branchlessPublications_, inspectionArtifacts_, splitSiblingMarking_;
    bool hoistCommitWordEnable_;
    bool groupCommitEvents_, unrollSiblingMarking_, restoreConsumedSiblingBit_, preciseScalarShadows_;
    bool guardWriteArguments_;
    bool compactNextArrays_;
    std::size_t smallNextArrayBytes_;
    bool bitmapNextArrayRows_;
    bool groupScalarNext_;
    std::string prefix_, class_;
    EmitPhaseTiming timing_{"context"};
    std::size_t writtenFunctions_ = 0, writtenBytes_ = 0, codeNodes_ = 0;
    void phase(const char* name) {
        if (!timing_.enabled()) return;
        std::size_t fields = 0;
        for (const auto& [store, members] : fields_) fields += members.size();
        timing_.mark(name, {{"owners", executionKeys_.size()}, {"member_groups", members_.size()},
            {"compute_owners", computeOwners_.size()}, {"fields", fields}, {"storage", storage_.size()},
            {"operation_names", operationNames_.size()}, {"value_names", valueNames_.size()},
            {"leaf_plans", leafPlans_.size()}, {"identity_elisions", identityElisions_.size()},
            {"leaf_elisions", leafElisions_.size()}, {"root_functions", functionNames_.size()},
            {"written_functions", writtenFunctions_}, {"written_bytes", writtenBytes_}, {"code_nodes", codeNodes_}});
    }
    std::map<Key, std::vector<OperationId>> members_;
    std::set<Key> executionKeys_;
    std::vector<const Key*> executionOwners_;
    std::map<Key, std::size_t> ordinal_;
    std::vector<Key> computeOwners_;
    std::vector<std::string> computeFunctionNames_;
    std::size_t sparseComputeByteCount_ = 0;
    std::size_t sparseComputeWordCount_ = 0;
    std::size_t guardedComputeBatchCount_ = 0;
    std::size_t inlinedTinyComputeNodes_ = 0;
    std::size_t colocatedComputeBatches_ = 0;
    std::map<std::size_t, std::size_t> computeBatchFunctionEnds_;
    std::size_t guardedInlineComputeWordCount_ = 0;
    std::unordered_map<ValueId, std::string, core::ValueIdHash> storage_;
    std::unordered_map<ValueId, OperationId, core::ValueIdHash> directStates_;
    std::unordered_map<ValueId, std::set<std::size_t>, core::ValueIdHash> fanout_;
    std::unordered_map<ValueId, std::set<std::size_t>, core::ValueIdHash> eventSubscribers_;
    std::unordered_map<OperationId, std::set<std::size_t>, core::OperationIdHash> stateFanout_;
    struct ArrayReader {
        std::size_t owner;
        std::vector<std::optional<uint64_t>> indices;
    };
    std::unordered_map<OperationId, std::vector<ArrayReader>, core::OperationIdHash> arrayReaders_;
    struct CommitStateSample {
        std::size_t slot;
        std::vector<ValueId> values;
    };
    std::unordered_map<OperationId, CommitStateSample, core::OperationIdHash> commitStateSamples_;
    std::unordered_map<ValueId, std::vector<std::size_t>, core::ValueIdHash> writerEnableBits_;
    std::unordered_map<OperationId, std::size_t, core::OperationIdHash> writerEnableOrdinal_;
    using Destinations = std::set<std::size_t>;
    std::vector<std::size_t> blockShadowFirstWord_;
    std::vector<std::uint64_t> shadowWordMasks_;
    std::unordered_map<OperationId, std::vector<std::size_t>, core::OperationIdHash> splitSiblingWords_;
    std::vector<bool> sparseCommitWords_;
    std::vector<std::size_t> emittedSparseCommitWords_;
    std::size_t hoistedCommitWordEnables_ = 0;
    std::size_t hoistedCommitSubwordEnables_ = 0;
    std::size_t groupedCommitEventGuards_ = 0;
    std::size_t unrolledSiblingStates_ = 0, restoredSiblingStates_ = 0;
    std::size_t preciseScalarShadowCount_ = 0;
    std::vector<Destinations> ownerShadows_;
    std::unordered_map<ValueId, Destinations, core::ValueIdHash> shadowFanout_;
    std::unordered_map<ValueId, Destinations, core::ValueIdHash> localStateShadowFanout_;
    std::unordered_map<OperationId, Destinations, core::OperationIdHash> stateShadows_;
    std::size_t shadowCount_ = 0;
    std::vector<OperationId> deferredTasks_;
    std::vector<OperationId> sampledFunctions_;
    std::unordered_map<ValueId, std::vector<OperationId>, core::ValueIdHash> monitorSubscribers_;
    std::unordered_set<ValueId, core::ValueIdHash> deferredOperands_;
    std::vector<core::Port> inputs_, outputs_;
    std::size_t commitEnableSegments_ = 0, commitSharedEnableGroups_ = 0;
    std::size_t publicationAggregationGroups_ = 0, publicationAggregationSites_ = 0;
    std::size_t privateMuxRegions_ = 0, privateMuxGuardedOps_ = 0, privateMuxMaxNodes_ = 0;
    std::size_t fusedPrivateMuxGroups_ = 0, fusedPrivateMuxes_ = 0;
    std::size_t promotedPrivateMuxGroups_ = 0, promotedPrivateMuxes_ = 0;
    std::size_t directArrayMuxes_ = 0;
    std::unordered_set<ValueId, core::ValueIdHash> changePublications_, pulsePublications_;
    std::unordered_set<OperationId, core::OperationIdHash> statePublications_;
    std::size_t computeDataEdges_ = 0, computeDependencyEdges_ = 0;
    std::size_t computeEffectFireOwners_ = 0, computeEffectFireEdges_ = 0;
    std::unordered_map<ValueId, std::string, core::ValueIdHash> fireExpressions_;
    std::unordered_map<ValueId, bool, core::ValueIdHash> viewOnly_;
    std::unordered_map<ValueId, ValueId, core::ValueIdHash> snapshotViews_;
    std::unordered_map<ValueId, std::string, core::ValueIdHash> constantSources_;
    std::unordered_map<ValueId, std::string, core::ValueIdHash> constantStrings_;
    std::unordered_map<ValueId, std::string, core::ValueIdHash> constantArrays_;
    std::unordered_set<ValueId, core::ValueIdHash> publishedConstants_;
    std::unordered_set<OperationId, core::OperationIdHash> identityElisions_;
    struct LeafPlan {
        enum class Kind { Source, Constant, Concat, Repeat, Mux };
        Kind kind = Kind::Source;
        ValueId source;
        int64_t width = 0;
        std::vector<LeafPlan> inputs;
    };
    std::unordered_map<OperationId, LeafPlan, core::OperationIdHash> leafPlans_;
    std::unordered_set<OperationId, core::OperationIdHash> leafElisions_;
    std::vector<OperationId> states_, edges_;
    std::map<std::string, std::vector<Local>> fields_;
    std::map<std::string, std::set<std::string>> fieldDeclarations_;
    std::map<std::string, ValueStructLayout> fieldLayouts_;
    std::vector<std::string> functionNames_;
    std::function<void(Function)> writeFunction_;
    std::set<std::string> publicFunctions_;
    std::string dpiDeclarations_;
    std::map<std::string, std::string> initFiles_;
    Function* function_ = nullptr;
    Key owner_;
    std::string computeActivationFlags_;
    std::size_t computeActivationBytes_ = 1;
    bool usesComputeActivationFlags_ = false;
    struct PublicationGroup {
        std::size_t expected = 0;
        std::size_t emitted = 0;
        std::string dirty;
    };
    struct PublicationKey {
        const Destinations* readers;
        const Destinations* shadows;
        bool operator<(const PublicationKey& other) const {
            return std::tie(*readers, *shadows) < std::tie(*other.readers, *other.shadows);
        }
    };
    PublicationKey publicationKey(ValueId id) const {
        static const Destinations empty;
        const auto readers = fanout_.find(id);
        const auto shadows = shadowFanout_.find(id);
        return {readers == fanout_.end() ? &empty : &readers->second,
                shadows == shadowFanout_.end() ? &empty : &shadows->second};
    }
    bool groupPublications_ = false;
    std::map<PublicationKey, PublicationGroup> publicationGroups_;
    std::set<std::string> localNames_;
    std::size_t temporary_ = 0;
    OperationId currentOperation_;
    std::unordered_map<ValueId, core::SemanticId, core::ValueIdHash> valueSourceNodes_;
    mutable std::unordered_map<OperationId, std::string, core::OperationIdHash> operationNames_;
    mutable std::unordered_map<ValueId, std::string, core::ValueIdHash> valueNames_;
    bool waveform_ = false;
    bool hasTasks_ = false;
    bool hasMonitor_ = false;
    bool hasStrobe_ = false;
    bool hasRandomState_ = false;
    struct CounterSite { OperationId operation; std::string category, function; };
    std::string counterSnapshot_;
    std::string counterBinding_;
    std::vector<std::string> counterBindingFiles_;
    std::vector<CounterSite> counterSites_;
    std::unordered_map<ValueId, std::string, core::ValueIdHash> packedNames_;
    std::string counterBinding(const std::filesystem::path& staging) const;
    std::string counterMetadata() const;
    std::string activationStats() const;
    std::string commitStats() const;
    std::string privateMuxStats() const;
    void codeMap(std::ostream& output, const std::vector<WrittenFunctions>& written,
                 const std::map<std::string, std::string>& sources) const;
    void countOperation(std::vector<Code>& code, OperationId op, std::string category = "operation") {
        if (counterSnapshot_.empty()) return;
        code.push_back(Code::line("++opExecCounts_[" + std::to_string(counterSites_.size()) + "];"));
        counterSites_.push_back({op, std::move(category), function_->name});
    }

    const Key& executionOwner(OperationId op) const {
        return *executionOwners_.at(op.index);
    }
    bool isCommitOwner(OperationId op) const {
        const auto& owner = executionOwner(op);
        return !owner.empty() && owner.front() == "commit";
    }
    const std::string& name(OperationId op) const;
    const std::string& valueName(ValueId id) const;
    void analyzeNames();
    core::SemanticId preferredSource(core::SemanticId first, core::SemanticId second) const;
    std::string semanticValueName(ValueId value) const;
    std::string operationSourceName(OperationId op) const;
    std::string qualifiedName(OperationId op, std::string semantic) const;
    std::string operationDescription(OperationId op) const;
    std::string valueDescription(ValueId value) const;
    std::string functionDescription(const Function& function, const Key& key) const;
    std::string packedPrefix(ValueId id) const {
        return valueName(id) + "_packed_";
    }
    std::string attr(OperationId op, std::string_view key, std::string fallback = {}) const {
        return ::wolvrix::lib::core::readAttribute<std::string>(graph_, op, key).value_or(std::move(fallback));
    }
    std::string fieldRef(std::string_view store, const std::string& member) const {
        return std::string(store) + "." + fieldLayouts_.at(std::string(store)).references.at(member);
    }
    std::string stateRef(OperationId state) const { return fieldRef(kCommittedState, name(state)); }
    std::string nextStateRef(OperationId state) const { return fieldRef(kNextState, name(state)); }
    std::string nextStateWritten(OperationId state);
    void enqueueNextCopy(std::vector<Code>& code, OperationId state);
    bool mayInterruptCompute(OperationId op) const;
    std::vector<OperationId> topological(const std::vector<OperationId>& ops) const;
    void analyze();
    void analyzeEventSubscriptions();
    void analyzeBoundaries();
    void analyzeShadows();
    void activateState(std::vector<Code>& code, OperationId state, std::span<const uint64_t> writtenIndices);
    void analyzeSnapshotViews();
    void analyzeLeafPlans();
    void emitLeaves(std::vector<Code>& code, const std::string& destination, const LogicalType& target,
                    const LeafPlan& plan, const std::string& offset = "0");
    ValueId arrayView(ValueId value) const;
    bool viewOnly(ValueId value);
    void field(std::string_view store, const std::string& type, const std::string& name, std::string comment = {}) {
        const auto declaration = type + " " + name;
        if (fieldDeclarations_[std::string(store)].insert(declaration).second) {
            if (comment.empty()) comment = std::string(store) + " bookkeeping field";
            fields_[std::string(store)].push_back({type, name, "{}", false, std::move(comment)});
        }
    }
    void field(std::string_view store, const std::string& type, OperationId op) {
        field(store, type, name(op), operationDescription(op));
    }
    void field(std::string_view store, const std::string& type, ValueId value) {
        field(store, type, valueName(value), valueDescription(value));
    }
    std::string local(const std::string& type, const std::string& name, std::string initializer = "{}", std::string comment = {}) {
        if (localNames_.insert(name).second)
            function_->locals.push_back({type, name, std::move(initializer), false, std::move(comment)});
        return "@" + name + "@";
    }
    std::string temporary(const std::string& type, std::string_view role = "scratch", ValueId value = {}) {
        const auto ordinal = temporary_++;
        const auto stem = value ? valueName(value) : currentOperation_ ? name(currentOperation_) :
            "runtime_" + readableIdentifier(function_->name);
        const auto member = stem + "_" + std::string(role) + "_t" + std::to_string(ordinal);
        auto comment = std::string(role) + "; " +
            (currentOperation_ ? operationDescription(currentOperation_) : "generated runtime helper in " + function_->name);
        return local(type, member, "{}", std::move(comment));
    }
    std::string read(ValueId id) {
        if (const auto found = directStates_.find(id); found != directStates_.end() && owner_ != Key{"commit"})
            return stateRef(found->second);
        if (const auto found = storage_.find(id); found != storage_.end()) return found->second;
        if (const auto found = constantSources_.find(id); found != constantSources_.end() &&
            (compactBoundaries_ || isCommitOwner(graph_.valueDef(id))))
            return found->second;
        if (const auto found = snapshotViews_.find(id); found != snapshotViews_.end()) return read(found->second);
        if (const auto found = constantStrings_.find(id); found != constantStrings_.end()) return found->second + "()";
        if (const auto found = constantArrays_.find(id); found != constantArrays_.end()) return found->second + "()";
        const auto& member = valueName(id);
        if (localNames_.contains(member)) return "@" + member + "@";
        return local(cppType(graph_.valueLogicalType(id)), member, "{}", valueDescription(id));
    }
    std::string readSource(ValueId id) {
        const auto found = constantSources_.find(id);
        if (found == constantSources_.end()) return read(id);
        const auto& producer = executionOwner(graph_.valueDef(id));
        const auto order = ordinal_.find(owner_);
        if (compactBoundaries_ || isCommitOwner(graph_.valueDef(id)) || producer == owner_ ||
            (publishedConstants_.contains(id) && ordinal_.contains(producer) &&
            (order == ordinal_.end() || ordinal_.at(producer) < order->second)))
            return found->second;
        return read(id);
    }
    std::string packed(ValueId id, std::vector<Code>& code, bool addressable = false);
    void copy(std::vector<Code>& code, const std::string& destination, const LogicalType& target,
              const std::string& source, const LogicalType& sourceType);
    void unpack(std::vector<Code>& code, const std::string& destination, const LogicalType& type,
                const std::string& scalar, int64_t sourceWidth);
    std::string pack(std::vector<Code>& code, const std::string& source, const LogicalType& type, const std::string& destination);
    void activate(std::vector<Code>& code, const Destinations& fanout, std::optional<std::size_t> current = {},
                  const std::string& changed = {}, std::string_view activity = "compute_partition_pending_bits");
    void markShadows(std::vector<Code>& code, const Destinations& destinations, const std::string& changed = {},
                     std::optional<std::size_t> excluded = {});
    void markOwnerShadows(std::vector<Code>& code, std::size_t owner);
    void markSiblingShadows(std::vector<Code>& code, OperationId state, std::optional<std::size_t> current);
    void buildSiblingShadowFunctions();
    static constexpr std::size_t siblingShadowInlineLimit_ = 16;
    static std::string siblingShadowName(OperationId state) {
        return "mark_commit_siblings_" + std::to_string(state.index);
    }
    void publishActivations(std::vector<Code>& code, ValueId id, const std::string& changed = {});
    bool operationIsElided(OperationId op) const;
    bool scalarPublication(ValueId value) const;
    void publishWriterEnables(std::vector<Code>& code, ValueId id, const std::string& source);
    void notifyMonitors(std::vector<Code>& code, ValueId id);
    void beginPublications(std::vector<Code>& code, const std::vector<OperationId>& ops);
    void finishPublications(std::vector<Code>& code);
    void publish(std::vector<Code>& code, ValueId value, const std::string& source);
    std::string fireExpression(ValueId value);
    std::string expression(OperationId op, ValueId result, std::vector<Code>& code);
    struct GuardedWrite {
        OperationId task;
        std::vector<OperationId> arguments;
    };
    struct ArrayWriterGroup {
        struct Writer {
            OperationId op;
            std::vector<OperationId> enable;
            std::vector<OperationId> data;
        };
        OperationId state;
        std::vector<uint64_t> indices;
        std::vector<Writer> writers;
        std::size_t begin = 0;
    };
    using GuardedOperations = std::unordered_set<OperationId, core::OperationIdHash>;
    GuardedWrite planGuardedWrite(const std::vector<OperationId>& ops) const;
    std::unordered_map<OperationId, ArrayWriterGroup, core::OperationIdHash>
        planArrayWriterGroups(const std::vector<OperationId>& ops, GuardedOperations& guarded);
    void emitArrayWriterGroup(std::vector<Code>& code, const ArrayWriterGroup& group);
    void operation(std::vector<Code>& code, OperationId op,
                   std::span<const OperationId> guardedArguments = {});
    void emitComputeOperations(std::vector<Code>& code, const std::vector<OperationId>& ops,
                               const GuardedWrite& guardedWrite);
    Function buildSuperNode(std::size_t ordinal, std::string functionName, std::string activationFlags,
                            std::size_t activationBytes);
    std::string writerEnable(OperationId op);
    void writer(std::vector<Code>& code, OperationId op, bool enableTest = true,
                std::optional<std::size_t> shadow = {}, std::span<const uint64_t> constantIndices = {});
    void dpi(std::vector<Code>& code, OperationId op);
    void task(std::vector<Code>& code, OperationId op, std::span<const OperationId> guardedArguments);
    void emitTaskCall(std::vector<Code>& code, OperationId op);
    static std::string outputTaskName(OperationId op) { return "output_task_" + std::to_string(op.index); }
    std::string outputTaskAddress(OperationId op) const { return "&" + class_ + "::" + outputTaskName(op); }
    void buildPhases();
    void buildStartupReset();
    void buildCommitStateSamples();
    void buildCommit();
    void buildCommitShadow(std::vector<Code>& code, const sim::CommitBlock& block, std::size_t index,
                           std::size_t slot, bool testEnable = true);
    Code guardCommitShadows(std::vector<Code> body, OperationId writer, const std::string& word,
                            std::uint64_t mask, bool wholeWord);
    ValueId commitShadowEnable(const sim::ShadowPartition& shadow) const;
    std::string buildSparseCommitWord(const sim::CommitBlock& block, std::size_t first, std::size_t end,
                                      std::size_t wordIndex, bool testEnable);
    OperationId commonCommitWordEnable(const sim::CommitBlock& block, std::size_t first, std::size_t end) const;
    void buildOutput();
    void buildInit();
    void buildConstantSources();
    void buildObservers();
    void buildRuntime();
    void addFunction(Function function, bool publicFunction = false) {
        if (function.comment.empty()) function.comment = functionDescription(function, {});
        if (publicFunction) publicFunctions_.insert(function.name);
        functionNames_.push_back(function.name);
        writeFunction_(std::move(function));
    }
    void inFunction(Function& function, const Key& key, const std::function<void(std::vector<Code>&)>& action) {
        function_ = &function; owner_ = key; packedNames_.clear(); localNames_.clear();
        groupPublications_ = false; publicationGroups_.clear();
        currentOperation_ = {};
        function.comment = functionDescription(function, key);
        for (const auto& local : function.locals) localNames_.insert(local.name);
        action(function.body); function_ = nullptr;
        groupPublications_ = false; publicationGroups_.clear();
    }
};

void CpuStEmitContext::analyzeNames() {
    if (const auto* tree = graph_.semanticTree()) {
        for (const auto& binding : graph_.semanticBindings()) {
            using Role = core::SemanticBindingRole;
            if (!binding.value || !tree->contains(binding.semantic) ||
                (binding.role != Role::Value && binding.role != Role::RegisterCurrent))
                continue;
            auto& selected = valueSourceNodes_[binding.value];
            selected = preferredSource(selected, binding.semantic);
        }
    }
    // The graph can contain millions of elided operations and values. Cache a
    // name only when the generated source or map references it, and attach
    // comments directly to declarations instead of retaining a second global
    // copy indexed by each long C++ name.
}

core::SemanticId CpuStEmitContext::preferredSource(core::SemanticId first, core::SemanticId second) const {
    if (!first) return second;
    const auto* tree = graph_.semanticTree();
    const auto score = [&](core::SemanticId id) {
        const auto name = tree->name(id);
        const auto leaf = name.substr(tree->namesFlattened() ? name.find_last_of('.') + 1 : 0);
        return std::tuple(leaf.starts_with('_'), name, id);
    };
    return score(second) < score(first) ? second : first;
}

std::string CpuStEmitContext::semanticValueName(ValueId value) const {
    const auto* tree = graph_.semanticTree();
    if (!tree) return {};
    if (const auto found = valueSourceNodes_.find(value); found != valueSourceNodes_.end())
        return tree->qualifiedName(found->second);
    core::SemanticId anchor = 0;
    for (const auto id : graph_.valueSemanticIds(value))
        if (tree->contains(id)) anchor = preferredSource(anchor, id);
    return anchor ? tree->qualifiedName(anchor) : std::string{};
}

std::string CpuStEmitContext::operationSourceName(OperationId op) const {
    const auto symbol = graph_.symbolText(graph_.operationSymbol(op));
    if (graph_.isDeclaredSymbol(graph_.operationSymbol(op)))
        return qualifiedName(op, std::string(symbol));
    const auto target = attr(op, "regSymbol", attr(op, "latchSymbol"));
    if (!target.empty()) return qualifiedName(op, target);
    if (const auto* tree = graph_.semanticTree()) {
        for (const auto result : graph_.opResults(op)) {
            if (auto source = semanticValueName(result); !source.empty()) return source;
        }
        const auto owners = graph_.opSemanticIds(op);
        if (owners.size() == 1 && tree->contains(owners.front()))
            return tree->qualifiedName(owners.front());
    }
    if (!symbol.empty() && !symbol.starts_with('_') && !symbol.starts_with("tmp_op_"))
        return qualifiedName(op, std::string(symbol));
    const auto kind = std::string(core::toString(graph_.opKind(op)));
    const auto label = qualifiedName(op, kind);
    return label == kind ? "generated_" + kind : label;
}

std::string CpuStEmitContext::qualifiedName(OperationId op, std::string semantic) const {
    const auto origins = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "originModules");
    if (!origins || origins->empty()) return semantic;
    std::string provenance = origins->front();
    if (semantic.starts_with(origins->front() + "$"))
        semantic.erase(0, origins->front().size() + 1);
    if (origins && origins->size() > 1) provenance += "_shared" + std::to_string(origins->size());
    return provenance + "_" + semantic;
}

const std::string& CpuStEmitContext::name(OperationId op) const {
    if (const auto found = operationNames_.find(op); found != operationNames_.end()) return found->second;
    const auto kind = core::toString(graph_.opKind(op));
    auto result = "op_" + readableIdentifier(operationSourceName(op)) +
        "_" + readableIdentifier(kind) + "_o" + std::to_string(op.index);
    return operationNames_.emplace(op, std::move(result)).first->second;
}

const std::string& CpuStEmitContext::valueName(ValueId value) const {
    if (const auto found = valueNames_.find(value); found != valueNames_.end()) return found->second;
    const auto symbol = graph_.symbolText(graph_.valueSymbol(value));
    const auto producer = graph_.valueDef(value);
    std::string provenance;
    if (graph_.valueIsInput(value)) provenance = std::string(graph_.symbol()) + "_input_" + std::string(symbol);
    else if (graph_.isDeclaredSymbol(graph_.valueSymbol(value)))
        provenance = producer ? qualifiedName(producer, std::string(symbol)) : "generated_unbound_" + std::string(symbol);
    else {
        provenance = semanticValueName(value);
        if (provenance.empty())
            provenance = producer ? operationSourceName(producer) : "generated_unbound_" + std::string(symbol);
    }
    auto result = "val_" + readableIdentifier(provenance) + "_v" + std::to_string(value.index);
    return valueNames_.emplace(value, std::move(result)).first->second;
}

std::string CpuStEmitContext::valueDescription(ValueId value) const {
    const auto producer = graph_.valueDef(value);
    return "value v" + std::to_string(value.index) + " symbol=" + std::string(graph_.symbolText(graph_.valueSymbol(value))) +
        (producer ? "; " + operationDescription(producer) : "; input/external value");
}

std::string CpuStEmitContext::operationDescription(OperationId op) const {
    std::string text = "op o" + std::to_string(op.index) + " " + std::string(core::toString(graph_.opKind(op))) +
        " symbol=" + std::string(graph_.symbolText(graph_.operationSymbol(op)));
    if (const auto origins = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "originModules"); origins && !origins->empty()) {
        text += "; origin=" + origins->front();
        if (origins->size() > 1) text += " (+" + std::to_string(origins->size() - 1) + " origins; see grhsim.txt)";
    } else text += "; origin unavailable/generated";
    if (const auto location = graph_.opSrcLoc(op)) {
        if (!location->file.empty()) text += "; source=" + location->file + ":" + std::to_string(location->line);
        if (!location->pass.empty()) text += "; pass=" + location->pass;
    }
    if (::wolvrix::lib::dialect::grhsim::isWriter(graph_.opKind(op))) text += "; target=" + attr(op, "regSymbol", attr(op, "latchSymbol"));
    if (const auto order = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "writerOrder")) text += "; writerOrder=" + std::to_string(*order);
    if (text.size() > 420) text = text.substr(0, 390) + "... (full origin in grhsim.txt)";
    return text;
}

std::string CpuStEmitContext::functionDescription(const Function& function, const Key& key) const {
    if (singleClock_) {
        if (function.name == "step") return "Execute one root clock cycle.";
        if (function.name == "p_compute") return "Evaluate active partitions in order and write NEXT.";
        if (function.name == "p_commit") return "Copy scheduled NEXT values and hand off next-cycle activity.";
        if (function.name == "p_output") return "Publish outputs from the committed state.";
    }
    static const std::map<std::string, std::string> phases{
        {"p_input", "Phase 1 Input: snapshot inputs and activate changed consumers."},
        {"p_event", "Phase 2 Event: detect edges and activate event consumers."},
        {"p_compute", "Phase 3 Compute: execute active supernodes in dependency order."},
        {"p_commit", "Phase 4 Commit: execute write blocks and decide whether to run another round."},
        {"p_output", "Phase 5 Output: publish ports and run deferred system tasks."},
        {"eval", "Evaluate one timeslot until the commit loop converges."},
        {"init", "Initialize model state, named stores and initial activity."}};
    if (const auto found = phases.find(function.name); found != phases.end()) return found->second;
    std::string text = function.name;
    if (!key.empty()) {
        text += "; execution owner=";
        for (std::size_t i = 0; i < key.size(); ++i) text += (i ? "/" : "") + key[i];
    }
    if (function.name.starts_with("commit_block_")) text += "; commit writers with the same priority and edge condition";
    else if (function.name.starts_with("sn_")) text += "; active compute supernode";
    else text += "; generated scheduling/runtime helper";
    return text;
}

std::vector<OperationId> CpuStEmitContext::topological(const std::vector<OperationId>& ops) const {
    std::unordered_map<OperationId, std::size_t, core::OperationIdHash> degree;
    std::unordered_map<OperationId, std::vector<OperationId>, core::OperationIdHash> successors;
    for (const auto op : ops) degree.emplace(op, 0);
    for (const auto op : ops) for (const auto value : graph_.opOperands(op)) {
        const auto producer = graph_.valueDef(value);
        if (degree.contains(producer)) { ++degree[op]; successors[producer].push_back(op); }
    }
    if (singleClock_) {
        std::unordered_map<OperationId, std::vector<std::pair<int64_t, OperationId>>, core::OperationIdHash> ordered;
        for (const auto op : ops) if (dialect::grhsim::isWriter(graph_.opKind(op))) {
            ordered[dialect::grhsim::writerTarget(graph_, op)].emplace_back(
                core::readAttribute<int64_t>(graph_, op, "writerOrder").value(), op);
        }
        for (auto& [state, writers] : ordered) {
            std::sort(writers.begin(), writers.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (std::size_t i = 1; i < writers.size(); ++i) {
                ++degree[writers[i].second];
                successors[writers[i-1].second].push_back(writers[i].second);
            }
        }
    }
    std::map<int64_t, OperationId> effects;
    for (const auto op : ops)
        if (const auto order = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "grhsim.effectOrder")) effects.emplace(*order, op);
    OperationId previous;
    for (const auto& [order, op] : effects) {
        if (previous) { ++degree[op]; successors[previous].push_back(op); } previous = op;
    }
    const auto compare = [](OperationId a, OperationId b) { return a.index > b.index; };
    std::priority_queue<OperationId, std::vector<OperationId>, decltype(compare)> ready(compare);
    for (const auto op : ops) if (!degree[op]) ready.push(op);
    std::vector<OperationId> result;
    while (!ready.empty()) {
        const auto op = ready.top(); ready.pop(); result.push_back(op);
        for (const auto next : successors[op]) if (--degree[next] == 0) ready.push(next);
    }
    if (result.size() != ops.size()) throw std::invalid_argument("CPU emitter encountered a cyclic operation/effect dependency");
    return result;
}

void CpuStEmitContext::analyze() {
    phase("analyze-start");
    analyzeNames();
    ValueId rootClock;
    if (singleClock_) {
        const auto clock = graph_.metadata("grhsim.clockPort");
        if (!clock || !std::holds_alternative<std::string>(*clock))
            throw std::invalid_argument("Single-clock model is missing its clock port binding");
        rootClock = graph_.inputPortValue(std::get<std::string>(*clock));
        if (!rootClock || graph_.valueType(rootClock) != core::ValueType::Logic ||
            graph_.valueWidth(rootClock) != 1 || !graph_.valueShape(rootClock).empty())
            throw std::invalid_argument("Single-clock model requires a one-bit input clock");
    }
    if (singleClock_) {
        if (const auto reset = graph_.metadata("grhsim.resetPort");
            reset && std::holds_alternative<std::string>(*reset))
            startupResetPort_ = graph_.inputPortValue(std::get<std::string>(*reset));
    }
    const auto throughAliases = [&](ValueId value) {
        for (auto op = graph_.valueDef(value); op && graph_.opKind(op) == dialect::grh::op::assign;
             op = graph_.valueDef(value)) {
            const auto source = graph_.opOperands(op).front();
            if (graph_.valueWidth(source) != graph_.valueWidth(value)) break;
            value = source;
        }
        return value;
    };
    phase("names-options");
    uint32_t lastOperation = 0;
    for (const auto op : graph_.operations()) lastOperation = std::max(lastOperation, op.index);
    executionOwners_.resize(static_cast<std::size_t>(lastOperation) + 1);
    for (const auto op : graph_.operations()) {
        auto key = core::readAttribute<Key>(graph_, op, sim::kPartition).value_or(Key{});
        if (key.size() == 3 && key[0] == "compute") key.resize(2);
        executionOwners_[op.index] = &*executionKeys_.insert(std::move(key)).first;
    }
    phase("execution-owners");

    waveform_ = options_.attributes.contains("waveform") && options_.attributes.at("waveform") != "none";
    for (const auto value : graph_.values()) (void)cppType(graph_.valueLogicalType(value));
    inputs_.assign(graph_.inputPorts().begin(), graph_.inputPorts().end());
    outputs_.assign(graph_.outputPorts().begin(), graph_.outputPorts().end());
    for (const auto& port : graph_.inoutPorts()) {
        inputs_.push_back({port.name + "_in", port.in});
        outputs_.push_back({port.name + "_out", port.out});
        outputs_.push_back({port.name + "_oe", port.oe});
    }
    std::set<std::string> ports;
    const auto validatePort = [&](const core::Port& port) {
        if (!ports.insert(identifier(port.name)).second)
            throw std::invalid_argument("CPU port names collide after C++ sanitization: " + port.name);
    };
    for (const auto& port : inputs_) {
        validatePort(port);
        field(kInputSnapshot, cppType(graph_.valueLogicalType(port.value)), port.value);
        storage_[port.value] = std::string(kInputSnapshot) + "." + valueName(port.value);
    }
    if (rootClock) {
        // Root clock data uses observe the high phase of every step.
        std::erase_if(inputs_, [rootClock](const auto& port) { return port.value == rootClock; });
    }
    for (const auto& port : outputs_) validatePort(port);

    for (const auto op : graph_.operations()) {
        if (const auto problem = core::verifyOpDefinition(graph_, op); !problem.empty()) throw std::invalid_argument(problem);
        const auto kind = graph_.opKind(op);
        if (kind == dialect::grh::op::registerDecl || kind == dialect::grh::op::latch) {
            const auto type = dialect::grh::stateLogicalType(graph_, op);
            if (type.kind != core::ValueType::Logic)
                throw std::invalid_argument("CPU real/string design state is not implemented");
            const auto init = dialect::grh::stateInitSpec(graph_, op);
            if (init.empty()) throw std::invalid_argument("CPU state initializer is missing");
            for (const auto& step : init)
                hasRandomState_ |= !step.seed && (step.kind == dialect::grh::InitKind::Random || step.random);
            states_.push_back(op);
            field(kCommittedState, cppType(type), op);
            continue;
        }
        if (kind == dialect::grh::op::dpicImport) continue;
        const auto& key = executionOwner(op);
        if (key.empty() && singleClock_ && sim::isStaticFireConstant(graph_, op)) continue;
        if (key.empty()) throw std::invalid_argument("CPU executable op is missing its partition");
        members_[key].push_back(op);
        if (kind == dialect::grhsim::op::edgeDetect) {
            edges_.push_back(op);
            field(kEdgeHistory, "bool", op);
        } else if (kind == dialect::grhsim::op::systemTask) {
            hasTasks_ = true;
            if (attr(op, "procKind") == "initial") field(kSystemState, "bool", op);
            const auto taskName = attr(op, "name");
            if (taskName == "monitor" || taskName == "strobe") {
                deferredTasks_.push_back(op);
                const auto args = graph_.opOperands(op).subspan(2);
                deferredOperands_.insert(args.begin(), args.end());
                if (taskName == "strobe") hasStrobe_ = true;
                else {
                    hasMonitor_ = true;
                    for (const auto arg : args) monitorSubscribers_[arg].push_back(op);
                }
            }
        } else if (kind == dialect::grhsim::op::systemFunction &&
                   dialect::grh::systemFunctionEffect(graph_, op) != "pure") {
            sampledFunctions_.push_back(op);
            field(kSystemState, "bool", op);
            hasRandomState_ = true;
        }
    }
    if (hasMonitor_) {
        field(kSystemState, "OutputTask", "active_monitor_site");
        field(kSystemState, "bool", "monitor_report_pending");
    }
    if (hasStrobe_) field(kSystemState, "std::vector<OutputTask>", "pending_strobe_calls");
    if (hasRandomState_) field(kSystemState, "std::uint64_t", "random_generator");
    phase("operation-members-and-states");
    std::map<Key, std::set<Key>> dependencies;
    for (const auto& [key, ops] : members_) if (key.size() == 2 && key[0] == "compute") {
        dependencies[key];
        for (const auto op : ops) for (const auto value : graph_.opOperands(op)) {
            const auto producer = graph_.valueDef(value); if (!producer) continue;
            const auto& from = executionOwner(producer);
            if (from != key && from.size() == 2 && from[0] == "compute") dependencies[key].insert(from);
        }
    }
    std::map<int64_t, Key> effects;
    for (const auto& [key, inputs] : dependencies) computeDataEdges_ += inputs.size();
    for (const auto& [key, ops] : members_) for (const auto op : ops)
        if (const auto order = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "grhsim.effectOrder")) effects.emplace(*order, key);
    Key previous;
    for (const auto& [order, key] : effects) {
        if (!previous.empty() && previous != key && dependencies.contains(key) && dependencies.contains(previous)) dependencies[key].insert(previous);
        previous = key;
    }
    for (const auto& [key, inputs] : dependencies) computeDependencyEdges_ += inputs.size();
    // The partition records include dependencies into writer sinks that are
    // subsequently detached from their Compute owners.
    if (const auto dataEdges = graph_.metadata(sim::kActivityDataEdges))
        computeDataEdges_ = std::get<std::vector<int64_t>>(*dataEdges).size() / 2;
    if (const auto dependencyEdges = graph_.metadata(sim::kActivityDependencyEdges))
        computeDependencyEdges_ = std::get<std::vector<int64_t>>(*dependencyEdges).size() / 2;
    const auto order = graph_.metadata(sim::kComputePartitionOrder).value();
    for (const auto& supernode : std::get<std::vector<std::string>>(order)) {
        Key key{"compute", supernode};
        // A partition containing only state writers still owns its shadows.
        members_.try_emplace(key);
        ordinal_.emplace(key, computeOwners_.size());
        computeOwners_.push_back(std::move(key));
    }
    phase("execution-dag-ordered");
    analyzeBoundaries();
    if (singleClock_) {
        const bool changeDrivenSystemTasks = graph_.metadata(sim::kChangeDrivenSystemTasks) ==
            std::optional<core::AttributeValue>(true);
        std::vector<std::size_t> firstNextOwners, lastNextOwners;
        std::unordered_set<OperationId, core::OperationIdHash> indexedArrayWrites, wholeArrayWrites;
        std::optional<std::size_t> lastInterruptibleOwner;
        sharedNextStates_.resize(computeOwners_.size());
        for (std::size_t ordinal = 0; ordinal < computeOwners_.size(); ++ordinal) {
            for (const auto op : members_.at(computeOwners_[ordinal])) {
                const auto kind = graph_.opKind(op);
                if (compactNextArrays_ && lastInterruptibleOwner != ordinal && mayInterruptCompute(op))
                    lastInterruptibleOwner = ordinal;
                if (dialect::grhsim::isWriter(kind)) {
                    const auto state = dialect::grhsim::writerTarget(graph_, op);
                    const auto type = dialect::grh::stateLogicalType(graph_, state);
                    if (compactNextArrays_ && !type.shape.empty()) {
                        const bool indexed = kind == dialect::grhsim::op::registerWriteArrayPort ||
                            kind == dialect::grhsim::op::registerWriteArrayMaskPort;
                        (indexed ? indexedArrayWrites : wholeArrayWrites).insert(state);
                    }
                    if (startupResetPort_ && kind == dialect::grhsim::op::registerWritePort &&
                        core::readAttribute<std::string>(graph_, op, "firrtl.resetWriter") == "async") {
                        const auto args = graph_.opOperands(op);
                        const auto data = throughAliases(args[2]);
                        const auto producer = graph_.valueDef(data);
                        if (throughAliases(args[1]) == startupResetPort_ && type.kind == core::ValueType::Logic &&
                            type.shape.empty() && graph_.valueWidth(data) == type.width && producer &&
                            graph_.opKind(producer) == dialect::grh::op::constant)
                            startupResetWrites_.emplace_back(state, data);
                    }
                    const auto [entry, inserted] = nextOrdinals_.emplace(state, nextStates_.size());
                    if (inserted) {
                        nextStates_.push_back(state);
                        nextWriterCounts_.push_back(0);
                        firstNextOwners.push_back(ordinal);
                        lastNextOwners.push_back(computeOwners_.size());
                    }
                    ++nextWriterCounts_[entry->second];
                    auto& lastOwner = lastNextOwners[entry->second];
                    if (lastOwner != ordinal) {
                        sharedNextStates_[ordinal].push_back(state);
                        if (!inserted) splitNextStates_.insert(state);
                        lastOwner = ordinal;
                    }
                } else if ((kind == dialect::grhsim::op::dpicCall ||
                            (kind == dialect::grhsim::op::systemTask && !changeDrivenSystemTasks)) &&
                           core::readAttribute<bool>(graph_, op, "eventDriven").value_or(false)) {
                    risingOwners_.insert(ordinal);
                }
            }
        }
        for (std::size_t slot = 0; slot < nextStates_.size(); ++slot) {
            const auto state = nextStates_[slot];
            const auto type = dialect::grh::stateLogicalType(graph_, state);
            if (compactNextArrays_ && !type.shape.empty()) {
                const auto firstWriter = firstNextOwners[slot];
                const auto readers = stateFanout_.find(state);
                // Every state read must materialize its value before any direct
                // write. An earlier callback can suspend Compute, so all direct
                // writers must also follow every potentially interruptible owner.
                const bool readsBeforeWrites = !arrayReadsOutsideCompute_.contains(state) &&
                    (readers == stateFanout_.end() || readers->second.empty() ||
                     *readers->second.rbegin() < firstWriter);
                if (readsBeforeWrites && (!lastInterruptibleOwner || *lastInterruptibleOwner < firstWriter)) {
                    inPlaceNextArrays_.insert(state);
                    continue;
                }
                const auto width = static_cast<std::size_t>(type.leafWidth());
                // The generated array stores whole native integers or _BitInt
                // leaves rounded to 64-bit words.
                const auto leafBytes = width <= 64 ? std::bit_ceil((width + 7) / 8) : (width + 63) / 64 * 8;
                const auto leaves = static_cast<std::size_t>(type.width) / width;
                if (leaves <= smallNextArrayBytes_ / leafBytes) {
                    smallNextArrays_.insert(state);
                } else {
                    const bool indexed = indexedArrayWrites.contains(state);
                    const bool whole = wholeArrayWrites.contains(state);
                    const auto depth = std::to_string(type.shape.front());
                    wholeWriteNextArrays_ += whole;
                    rowNextStates_.insert(state);
                    if (indexed && bitmapNextArrayRows_) {
                        bitmapNextArrays_.insert(state);
                        field("next_array_rows", "PendingArrayBitmap<" + depth + ", " +
                            (whole ? "true" : "false") + ">", state);
                    } else {
                        const auto rowIndex = type.shape.front() <= 65536 ? "std::uint16_t" : "std::uint32_t";
                        field("next_array_rows", "PendingArrayRows<" + depth + ", " + rowIndex + ", " +
                            (indexed ? "true" : "false") + ", " + (whole ? "true" : "false") + ">", state);
                    }
                }
            }
            field(kNextState, cppType(type), state);
        }
        for (auto& states : sharedNextStates_)
            std::erase_if(states, [&](OperationId state) {
                return rowNextStates_.contains(state) || smallNextArrays_.contains(state) || inPlaceNextArrays_.contains(state) ||
                    nextWriterCounts_[nextOrdinals_.at(state)] == 1;
            });
        if (groupScalarNext_ || !smallNextArrays_.empty() || !bitmapNextArrays_.empty())
            planScalarNextGroups(lastNextOwners);

        // A change-driven reset group ordinarily subscribes only to its
        // expression inputs. A mixed writer can also require it to run when
        // the group stays asserted and an ordinary write stages a new value.
        const auto inhibitsReset = [&](ValueId enable, ValueId reset) {
            std::vector<ValueId> pending{enable};
            // Ingest can add gate and bounds predicates around the inhibit.
            // Treat a large or unfamiliar expression conservatively.
            for (std::size_t inspected = 0; !pending.empty() && inspected < 16; ++inspected) {
                const auto value = throughAliases(pending.back());
                pending.pop_back();
                const auto op = graph_.valueDef(value);
                if (!op) continue;
                const auto kind = graph_.opKind(op);
                const auto args = graph_.opOperands(op);
                if (kind == dialect::grh::op::bitNot && throughAliases(args.front()) == reset) return true;
                if (kind == dialect::grh::op::bitAnd) pending.insert(pending.end(), args.begin(), args.end());
            }
            return false;
        };
        std::unordered_map<OperationId, ValueId, core::OperationIdHash> resetEnables;
        for (const auto state : splitNextStates_) resetEnables.emplace(state, ValueId{});
        for (const auto& key : computeOwners_) if (key[1].starts_with(sim::kResetPartitionPrefix)) {
            for (const auto op : members_.at(key)) {
                const auto state = dialect::grhsim::writerTarget(graph_, op);
                if (const auto enable = resetEnables.find(state); enable != resetEnables.end())
                    enable->second = throughAliases(graph_.opOperands(op)[1]);
            }
        }
        for (const auto& key : computeOwners_) if (!key[1].starts_with(sim::kResetPartitionPrefix)) {
            for (const auto op : members_.at(key)) {
                if (!dialect::grhsim::isWriter(graph_.opKind(op))) continue;
                const auto state = dialect::grhsim::writerTarget(graph_, op);
                const auto reset = resetEnables.find(state);
                if (reset != resetEnables.end() && !inhibitsReset(graph_.opOperands(op)[1], reset->second))
                    resetWakeOwners_.emplace(state, lastNextOwners[nextOrdinals_.at(state)]);
            }
        }
    } else analyzeEventSubscriptions();
    analyzeSnapshotViews();
    phase("snapshot-views");
    for (const auto op : graph_.operations()) if (graph_.opKind(op) == ::wolvrix::lib::dialect::grh::op::assign)
        (void)viewOnly(graph_.opResults(op)[0]);
    phase("assign-views");
    // Remove only dead local projections into the proven identity views.
    bool removed = true;
    std::size_t projectionRounds = 0;
    while (removed) {
        ++projectionRounds;
        removed = false;
        for (const auto op : graph_.operations()) {
            const auto kind = graph_.opKind(op);
            if (identityElisions_.contains(op) || (kind != ::wolvrix::lib::dialect::grh::op::assign && kind != ::wolvrix::lib::dialect::grh::op::sliceStatic)) continue;
            const auto results = graph_.opResults(op);
            if (results.size() != 1) continue;
            const auto id = results[0];
            if (storage_.contains(id) || graph_.valueIsOutput(id)) continue;
            const auto users = graph_.valueUsers(id);
            if (users.empty()) continue;
            bool dead = true;
            for (const auto& use : users)
                dead &= executionOwner(use.operation) == executionOwner(op) && identityElisions_.contains(use.operation);
            if (dead) { identityElisions_.insert(op); removed = true; }
        }
        timing_.mark("dead-projection-round", {{"round", projectionRounds},
            {"scanned", graph_.operations().size()}, {"elisions", identityElisions_.size()}, {"changed", removed}});
    }
    phase("dead-projections");
    analyzeLeafPlans();
    phase("leaf-plans");
    for (const auto op : graph_.operations()) {
        if (graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::constant) continue;
        const auto id = graph_.opResults(op)[0];
        const auto type = graph_.valueLogicalType(id);
        const bool inlineConstant = compactBoundaries_ || isCommitOwner(op);
        if (type.kind == core::ValueType::String)
            constantStrings_.emplace(id, "constant_" + valueName(id));
        else if (type.kind == core::ValueType::Logic && type.shape.empty()) {
            auto text = literal(bits(attr(op, "constValue"), type.width, type.isSigned), type);
            if (inlineConstant || type.width <= 64) constantSources_.emplace(id, std::move(text));
        } else if (inlineConstant && type.kind == core::ValueType::Logic && !storage_.contains(id)) {
            constantArrays_.emplace(id, "constant_" + valueName(id));
        } else if (inlineConstant && type.kind == core::ValueType::Real && !storage_.contains(id)) {
            const auto raw = graph_.getOperation(op).attr("constValue");
            auto text = std::holds_alternative<double>(*raw) ? std::to_string(std::get<double>(*raw)) : std::get<std::string>(*raw);
            constantSources_.emplace(id, std::move(text));
        }
    }
    phase("constant-literals");
    // Named stores expose semantic state and boundary fields directly.
    for (const auto& [store, fields] : fields_)
        fieldLayouts_.emplace(store, writeDirectValueLayout(store + "Type", fields));
    phase("field-layouts");
    for (auto& [value, reference] : storage_) {
        const auto separator = reference.find('.');
        reference = fieldRef(reference.substr(0, separator), reference.substr(separator + 1));
    }
    if (rootClock) rootClockSample_ = storage_.at(rootClock);
    phase("storage-references");
    phase("analyze-done");
}

void CpuStEmitContext::analyzeEventSubscriptions() {
    // A held Or/Assign may remain true between consecutive edge pulses.
    // Effect owners must subscribe to each leaf pulse, not only changes to
    // the held join. Keep normal value publications and effect order intact.
    std::unordered_map<ValueId, std::vector<ValueId>, core::ValueIdHash> leaves;
    const auto collect = [&](auto&& self, ValueId value) -> const std::vector<ValueId>& {
        if (const auto found = leaves.find(value); found != leaves.end()) return found->second;
        std::vector<ValueId> result;
        const auto producer = graph_.valueDef(value);
        if (!producer) throw std::logic_error("CPU effect fire has no producer");
        const auto kind = graph_.opKind(producer);
        if (kind == ::wolvrix::lib::dialect::grhsim::op::edgeDetect) result.push_back(value);
        else if (kind == ::wolvrix::lib::dialect::grh::op::assign || kind == ::wolvrix::lib::dialect::grh::op::bitOr) {
            for (const auto input : graph_.opOperands(producer)) {
                const auto& source = self(self, input);
                result.insert(result.end(), source.begin(), source.end());
            }
            std::sort(result.begin(), result.end(), [](ValueId a, ValueId b) { return a.index < b.index; });
            result.erase(std::unique(result.begin(), result.end()), result.end());
        } else if (kind != ::wolvrix::lib::dialect::grh::op::constant) {
            throw std::logic_error("CPU effect fire has an invalid producer");
        }
        return leaves.emplace(value, std::move(result)).first->second;
    };
    std::vector<bool> effectOwners(computeOwners_.size());
    for (const auto& key : computeOwners_) for (const auto op : members_.at(key)) {
        const auto kind = graph_.opKind(op);
        if (kind != ::wolvrix::lib::dialect::grhsim::op::dpicCall && kind != ::wolvrix::lib::dialect::grhsim::op::systemTask) continue;
        const auto ordinal = ordinal_.at(key);
        const auto& pulses = collect(collect, graph_.opOperands(op)[0]);
        if (!pulses.empty()) effectOwners[ordinal] = true;
        for (const auto pulse : pulses)
            computeEffectFireEdges_ += eventSubscribers_[pulse].insert(ordinal).second;
    }
    computeEffectFireOwners_ = std::count(effectOwners.begin(), effectOwners.end(), true);
}

void CpuStEmitContext::analyzeShadows() {
    if (!shadowCommit_) return;
    ownerShadows_.resize(computeOwners_.size());
    blockShadowFirstWord_.reserve(schedule_.blocks.size());
    std::vector<bool> preciseOwners(computeOwners_.size());
    if (preciseScalarShadows_ && compactBoundaries_ && branchlessPublications_) {
        for (std::size_t owner = 0; owner < computeOwners_.size(); ++owner) {
            const auto& operations = members_.at(computeOwners_[owner]);
            preciseOwners[owner] = std::all_of(operations.begin(), operations.end(), [&](const auto op) {
                const auto effect = core::operationEffect(graph_, op);
                if (effect != core::OpEffect::Pure && effect != core::OpEffect::ReadState) return false;
                const auto numeric = [&](ValueId id) { return graph_.valueType(id) == core::ValueType::Logic; };
                return std::ranges::all_of(graph_.opOperands(op), numeric) &&
                    std::ranges::all_of(graph_.opResults(op), numeric);
            });
        }
    }
    for (const auto& block : schedule_.blocks) {
        const auto firstWord = shadowWordMasks_.size();
        blockShadowFirstWord_.push_back(firstWord);
        if (block.levelSensitive || block.edges.empty()) continue;
        for (std::size_t i = 0; i < block.shadows.size(); ++i) {
            const auto& shadow = block.shadows[i];
            const auto slot = firstWord * 64 + i;
            if (i % 64 == 0) shadowWordMasks_.push_back(0);
            shadowWordMasks_.back() |= std::uint64_t{1} << (slot % 64);
            ++shadowCount_;
            const Key computeKey{"compute", shadow.computeOwner};
            const auto owner = ordinal_.at(computeKey);
            const auto narrowScalar = [](const LogicalType& type) {
                return type.kind == core::ValueType::Logic && type.domain == core::LogicDomain::TwoState &&
                    type.shape.empty() && type.width <= 64;
            };
            const auto plainScalarWriter = [&](const auto op) {
                if (graph_.opKind(op) != dialect::grhsim::op::registerWritePort) return false;
                const auto target = dialect::grhsim::writerTarget(graph_, op);
                return narrowScalar(dialect::grh::stateLogicalType(graph_, target)) &&
                    std::ranges::all_of(graph_.opOperands(op).subspan(1), [&](ValueId id) {
                        return narrowScalar(graph_.valueLogicalType(id));
                    });
            };
            // Repeating an unchanged scalar write cannot request another round.
            // Array writes can request a round even when they store the same value.
            const bool precise = preciseOwners[owner] &&
                std::ranges::all_of(shadow.writers, plainScalarWriter);
            if (precise) ++preciseScalarShadowCount_;
            else ownerShadows_.at(owner).insert(slot);
            for (const auto op : shadow.writers) {
                stateShadows_[dialect::grhsim::writerTarget(graph_, op)].insert(slot);
                // Fire selects the block. It must never dirty a shadow.
                for (const auto input : graph_.opOperands(op).subspan(1)) {
                    const auto producer = graph_.valueDef(input);
                    if (producer) {
                        const auto kind = graph_.opKind(producer);
                        if (kind == dialect::grh::op::constant) continue;
                        if (!precise && executionOwner(producer) == computeKey) {
                            if (compactBoundaries_ && (kind == dialect::grh::op::registerReadPort ||
                                                       kind == dialect::grh::op::latchReadPort))
                                localStateShadowFanout_[input].insert(slot);
                            continue;
                        }
                    }
                    shadowFanout_[input].insert(slot);
                }
            }
        }
    }
}

void CpuStEmitContext::analyzeBoundaries() {
    analyzeShadows();
    std::size_t writerCount = 0;
    if (!branchlessPublications_) for (const auto& block : schedule_.blocks) {
        for (const auto writer : block.writers) {
            const bool latch = graph_.opKind(writer) == dialect::grhsim::op::latchWritePort;
            const auto enable = graph_.opOperands(writer)[latch ? 0 : 1];
            const auto producer = graph_.valueDef(enable);
            if (producer && graph_.opKind(producer) == dialect::grh::op::constant) continue;
            writerEnableOrdinal_.emplace(writer, writerCount);
            writerEnableBits_[enable].push_back(writerCount++);
        }
    }
    std::unordered_set<ValueId, core::ValueIdHash> outputValues;
    for (const auto& port : outputs_) outputValues.insert(port.value);
    std::map<std::size_t, std::vector<ValueId>> commitOnlyValues;
    const auto addBoundary = [&](ValueId value, std::string_view store) {
        storage_[value] = std::string(store) + "." + valueName(value);
        field(store, cppType(graph_.valueLogicalType(value)), value);
    };
    for (const auto value : graph_.values()) {
        const auto producer = graph_.valueDef(value);
        const Key noOwner;
        const auto& producerOwner = producer ? executionOwner(producer) : noOwner;
        const auto users = graph_.valueUsers(value);
        const auto commitOnly = !users.empty() && !outputValues.contains(value) &&
            std::all_of(users.begin(), users.end(), [&](const auto& user) {
                return dialect::grhsim::isWriter(graph_.opKind(user.operation));
            });
        const bool traced = waveform_ && graph_.isDeclaredSymbol(graph_.valueSymbol(value));
        const auto kind = producer ? graph_.opKind(producer) : core::OperationKind{};
        if (producer && kind == dialect::grh::op::constant && !traced &&
            (compactBoundaries_ || isCommitOwner(producer) || (singleClock_ && producerOwner.empty()))) {
            identityElisions_.insert(producer);
            continue;
        }
        if (compactBoundaries_ && producer && !deferredOperands_.contains(value) &&
            (kind == dialect::grh::op::registerReadPort || kind == dialect::grh::op::latchReadPort) &&
            graph_.opOperands(producer).empty() && graph_.valueLogicalType(value).shape.empty()) {
            const auto state = graph_.findOperation(attr(producer, kind == dialect::grh::op::latchReadPort ? "latchSymbol" : "regSymbol"));
            if (!state) throw std::invalid_argument("CPU state read target is missing");
            if (graph_.valueLogicalType(value) == dialect::grh::stateLogicalType(graph_, state)) {
                directStates_.emplace(value, state);
                const auto stateReadOwner = ordinal_.find(producerOwner);
                for (const auto& user : users) {
                    const auto reader = ordinal_.find(executionOwner(user.operation));
                    if (reader != ordinal_.end()) stateFanout_[state].insert(reader->second);
                }
                const bool commitRead = !singleClock_ && std::any_of(users.begin(), users.end(), [&](const auto& user) {
                    return dialect::grhsim::isWriter(graph_.opKind(user.operation));
                });
                if (!commitRead) {
                    identityElisions_.insert(producer);
                    continue;
                }
                // Refresh Commit's copy at the round boundary, including for
                // reads whose Activity owner has no runtime Compute consumers.
                identityElisions_.insert(producer);
                auto sample = commitStateSamples_.try_emplace(
                    state, CommitStateSample{commitStateSamples_.size(), {}}).first;
                sample->second.values.push_back(value);
                if (const auto local = localStateShadowFanout_.find(value); local != localStateShadowFanout_.end())
                    shadowFanout_[value].insert(local->second.begin(), local->second.end());
                if (commitOnly && stateReadOwner != ordinal_.end())
                    commitOnlyValues[stateReadOwner->second].push_back(value);
                else addBoundary(value, kComputeBoundary);
                continue;
            }
        }
        bool boundary = deferredOperands_.contains(value) || writerEnableBits_.contains(value);
        boundary |= traced;
        boundary |= outputValues.contains(value) && producerOwner != Key{"output"};
        for (const auto& user : users) {
            const auto& target = executionOwner(user.operation);
            if (target == producerOwner) continue;
            boundary = true;
            // Event-driven calls subscribe to their detector pulses directly.
            // Data users still observe ordinary changes to the same Value.
            if (producerOwner == Key{"event"} && user.operandIndex == 0 &&
                (graph_.opKind(user.operation) == dialect::grhsim::op::systemTask ||
                 graph_.opKind(user.operation) == dialect::grhsim::op::dpicCall) &&
                core::readAttribute<bool>(graph_, user.operation, "eventDriven").value_or(false))
                continue;
            if (const auto found = ordinal_.find(target); found != ordinal_.end()) fanout_[value].insert(found->second);
        }
        if (storage_.contains(value)) continue;
        if (!producer) {
            if (!users.empty() || outputValues.contains(value)) throw std::invalid_argument("CPU value has no input or producer");
            continue;
        }
        boundary |= core::readAttribute<bool>(graph_, producer, "grhsim.sampleBoundary").value_or(false);
        boundary |= kind == dialect::grhsim::op::edgeDetect || kind == dialect::grhsim::op::dpicCall ||
            (kind == dialect::grhsim::op::systemFunction && dialect::grh::systemFunctionEffect(graph_, producer) != "pure");
        if (boundary) {
            const auto store = kind == dialect::grhsim::op::edgeDetect ? kEdgeFire : kComputeBoundary;
            const auto owner = ordinal_.find(producerOwner);
            if (compactBoundaries_ && commitOnly && !traced && store == kComputeBoundary && owner != ordinal_.end())
                commitOnlyValues[owner->second].push_back(value);
            else addBoundary(value, store);
        }
    }
    for (const auto& [owner, values] : commitOnlyValues)
        for (const auto value : values) addBoundary(value, kComputeBoundary);
    localStateShadowFanout_.clear();
    std::vector<bool> effectOwners(computeOwners_.size());
    for (std::size_t owner = 0; owner < computeOwners_.size(); ++owner) {
        const auto& ops = members_.at(computeOwners_[owner]);
        effectOwners[owner] = std::any_of(ops.begin(), ops.end(), [&](const auto op) {
            return core::operationEffect(graph_, op) == core::OpEffect::External;
        });
    }
    for (const auto op : graph_.operations()) {
        const auto kind = graph_.opKind(op);
        if (!dialect::grh::isRegisterReadPortKind(kind) && kind != dialect::grh::op::latchReadPort) continue;
        if (directStates_.contains(graph_.opResults(op).front())) continue;
        const auto state = graph_.findOperation(attr(op, kind == dialect::grh::op::latchReadPort ? "latchSymbol" : "regSymbol"));
        if (!state) throw std::invalid_argument("CPU state read target is missing");
        if (const auto found = ordinal_.find(executionOwner(op)); found != ordinal_.end()) {
            stateFanout_[state].insert(found->second);
            if (!singleClock_ && !dialect::grh::stateLogicalType(graph_, state).shape.empty()) {
                ArrayReader reader{found->second, {}};
                // Keep the original activation of external effects sharing a reader's owner.
                if (!effectOwners[reader.owner]) {
                    for (const auto index : graph_.opOperands(op))
                        reader.indices.push_back(boundedSimulationConstantIndex(graph_, index));
                }
                arrayReaders_[state].push_back(std::move(reader));
            }
        } else if (singleClock_ && compactNextArrays_ && executionOwner(op) != Key{"output"}) {
            // Output readers run after Commit and observe the same new state.
            arrayReadsOutsideCompute_.insert(state);
        }
    }
    phase("boundary-values-and-fanout");
}

void CpuStEmitContext::analyzeSnapshotViews() {
    phase("snapshot-views-start");
    const auto localView = [&](ValueId value, const Key& key) {
        const auto producer = graph_.valueDef(value);
        return producer && executionOwner(producer) == key && !storage_.contains(value) &&
            !graph_.valueIsOutput(value);
    };
    for (const auto op : graph_.operations()) {
        if (graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::arrayCreate) continue;
        const auto id = graph_.opResults(op)[0];
        const auto type = graph_.valueLogicalType(id);
        const auto& key = executionOwner(op);
        if (type.shape.empty() || type.kind != core::ValueType::Logic || !localView(id, key)) continue;
        ValueId source; int64_t offset = 0; bool valid = true;
        for (auto arg : graph_.opOperands(op)) {
            while (localView(arg, key) && graph_.opKind(graph_.valueDef(arg)) == ::wolvrix::lib::dialect::grh::op::assign) {
                const auto input = graph_.opOperands(graph_.valueDef(arg))[0];
                if (graph_.valueLogicalType(input) != graph_.valueLogicalType(arg)) break;
                arg = input;
            }
            const auto slice = graph_.valueDef(arg);
            const auto partType = graph_.valueLogicalType(arg);
            if (!localView(arg, key) || !partType.shape.empty() || partType != leafType(type) ||
                graph_.opKind(slice) != ::wolvrix::lib::dialect::grh::op::sliceStatic ||
                ::wolvrix::lib::core::readAttribute<int64_t>(graph_, slice, "sliceStart").value_or(-1) != offset ||
                ::wolvrix::lib::core::readAttribute<int64_t>(graph_, slice, "sliceEnd").value_or(-1) != offset + partType.width - 1) { valid = false; break; }
            const auto input = graph_.opOperands(slice)[0];
            if (!storage_.contains(input) || graph_.valueLogicalType(input) != type || (source && source != input)) { valid = false; break; }
            source = input; offset += partType.width;
        }
        if (valid && source && offset == type.width) { snapshotViews_.emplace(id, source); identityElisions_.insert(op); }
    }
    timing_.mark("snapshot-array-identities", {{"views", snapshotViews_.size()}, {"elisions", identityElisions_.size()}});
    // Preserve scalar view handling, while forwarding shaped aliases all the
    // way to scalar consumers such as mux through their original snapshot.
    bool changed = true;
    std::size_t rounds = 0;
    while (changed) {
        ++rounds;
        changed = false;
        for (const auto op : graph_.operations()) {
            if (graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::assign) continue;
            const auto id = graph_.opResults(op)[0]; const auto type = graph_.valueLogicalType(id);
            const auto& key = executionOwner(op);
            if (type.shape.empty() || snapshotViews_.contains(id) || !localView(id, key)) continue;
            auto value = graph_.opOperands(op)[0];
            while (graph_.valueShape(value).empty() && localView(value, key) &&
                   graph_.opKind(graph_.valueDef(value)) == ::wolvrix::lib::dialect::grh::op::assign) {
                const auto input = graph_.opOperands(graph_.valueDef(value))[0];
                if (scalarType(graph_.valueLogicalType(value)) != scalarType(type) ||
                    scalarType(graph_.valueLogicalType(input)) != scalarType(type)) break;
                value = input;
            }
            if (const auto found = snapshotViews_.find(value); found != snapshotViews_.end() && graph_.valueLogicalType(value) == type && localView(value, key)) {
                snapshotViews_.emplace(id, found->second); identityElisions_.insert(op); changed = true;
            }
        }
        timing_.mark("snapshot-alias-round", {{"round", rounds}, {"scanned", graph_.operations().size()},
            {"views", snapshotViews_.size()}, {"changed", changed}});
    }
}

void CpuStEmitContext::analyzeLeafPlans() {
    phase("leaf-plans-start");
    std::unordered_set<OperationId, core::OperationIdHash> candidates;
    std::size_t scanned = 0, attempted = 0;
    const auto dataUse = [&](OperationId op, std::size_t index) {
        return graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::mux || index != 0;
    };
    for (const auto root : graph_.operations()) {
        ++scanned;
        if (timing_.enabled() && scanned % 1048576 == 0)
            timing_.mark("leaf-plan-progress", {{"scanned", scanned}, {"attempted", attempted},
                {"plans", leafPlans_.size()}, {"candidates", candidates.size()}});
        const auto kind = graph_.opKind(root);
        if (kind != ::wolvrix::lib::dialect::grh::op::assign && kind != ::wolvrix::lib::dialect::grh::op::concat &&
            kind != ::wolvrix::lib::dialect::grh::op::replicate && kind != ::wolvrix::lib::dialect::grh::op::mux) continue;
        const auto results = graph_.opResults(root);
        if (results.size() != 1 || identityElisions_.contains(root)) continue;
        const auto target = graph_.valueLogicalType(results[0]);
        if (target.kind != core::ValueType::Logic || target.shape.empty() ||
            target.width <= 64 || target.leafWidth() > 64) continue;
        ++attempted;
        const auto& key = executionOwner(root);
        const auto compatible = [&](const LogicalType& type) {
            return type.kind == target.kind && type.domain == target.domain &&
                type.width % target.leafWidth() == 0;
        };
        std::unordered_set<OperationId, core::OperationIdHash> followed;
        std::size_t nodes = 0;
        std::function<std::optional<LeafPlan>(ValueId, std::size_t)> valuePlan;
        std::function<std::optional<LeafPlan>(OperationId, std::size_t)> operationPlan;
        operationPlan = [&](OperationId op, std::size_t depth) -> std::optional<LeafPlan> {
            if (depth > 64 || ++nodes > 4096) return {};
            const auto args = graph_.opOperands(op);
            const auto type = graph_.valueLogicalType(graph_.opResults(op)[0]);
            if (!compatible(type)) return {};
            const auto kind = graph_.opKind(op);
            if (kind == ::wolvrix::lib::dialect::grh::op::assign) {
                if (args.size() != 1 || graph_.valueWidth(args[0]) != type.width) return {};
                return valuePlan(args[0], depth + 1);
            }
            LeafPlan plan; plan.width = type.width;
            if (kind == ::wolvrix::lib::dialect::grh::op::constant) {
                if (!args.empty() || type.domain != core::LogicDomain::TwoState || type.width <= 64) return {};
                plan.kind = LeafPlan::Kind::Constant; plan.source = graph_.opResults(op)[0];
            } else if (kind == ::wolvrix::lib::dialect::grh::op::concat) {
                plan.kind = LeafPlan::Kind::Concat;
                int64_t width = 0;
                // The last concat operand supplies the low array leaves.
                for (std::size_t i = args.size(); i-- > 0;) {
                    auto input = valuePlan(args[i], depth + 1);
                    if (!input) return {};
                    width += input->width; plan.inputs.push_back(std::move(*input));
                }
                if (width != type.width || plan.inputs.empty()) return {};
            } else if (kind == ::wolvrix::lib::dialect::grh::op::replicate) {
                if (args.size() != 1) return {};
                auto input = valuePlan(args[0], depth + 1);
                const auto count = ::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, "rep").value_or(0);
                if (!input || count <= 0 || type.width / count != input->width || type.width % count) return {};
                plan.kind = LeafPlan::Kind::Repeat; plan.inputs.push_back(std::move(*input));
            } else if (kind == ::wolvrix::lib::dialect::grh::op::mux) {
                if (args.size() != 3 || graph_.valueWidth(args[1]) != type.width || graph_.valueWidth(args[2]) != type.width) return {};
                auto yes = valuePlan(args[1], depth + 1), no = valuePlan(args[2], depth + 1);
                if (!yes || !no) return {};
                plan.kind = LeafPlan::Kind::Mux; plan.source = args[0];
                plan.inputs.push_back(std::move(*yes)); plan.inputs.push_back(std::move(*no));
            } else return {};
            return plan;
        };
        valuePlan = [&](ValueId value, std::size_t depth) -> std::optional<LeafPlan> {
            const auto type = graph_.valueLogicalType(value);
            if (!compatible(type)) return {};
            if (!type.shape.empty()) {
                if (type.leafWidth() != target.leafWidth()) return {};
                return LeafPlan{LeafPlan::Kind::Source, value, type.width, {}};
            }
            const auto producer = graph_.valueDef(value);
            const bool privateValue = producer && executionOwner(producer) == key && !storage_.contains(value) &&
                !graph_.valueIsOutput(value);
            if (privateValue) {
                auto plan = operationPlan(producer, depth);
                if (plan) { followed.insert(producer); return plan; }
            }
            // Materialized scalar snapshots remain terminals; do not chase
            // their producers or create wide right-shift loops for them.
            if (type.width <= 64) return LeafPlan{LeafPlan::Kind::Source, value, type.width, {}};
            return {};
        };
        auto plan = operationPlan(root, 0);
        if (!plan || plan->kind == LeafPlan::Kind::Source) continue;
        leafPlans_.emplace(root, std::move(*plan));
        candidates.insert(followed.begin(), followed.end());
    }
    timing_.mark("leaf-plans-built", {{"scanned", scanned}, {"attempted", attempted},
        {"plans", leafPlans_.size()}, {"candidates", candidates.size()}});
    // One target may expand a private scalar while another leaf width must
    // read its materialized value. Pin every terminal in the final plans,
    // including mux controls; a successful root alone is not use coverage.
    std::unordered_set<OperationId, core::OperationIdHash> materialized;
    const auto retain = [&](auto&& self, const LeafPlan& plan) -> void {
        if (plan.kind == LeafPlan::Kind::Source || plan.kind == LeafPlan::Kind::Mux)
            materialized.insert(graph_.valueDef(plan.source));
        for (const auto& input : plan.inputs) self(self, input);
    };
    for (const auto& [op, plan] : leafPlans_) retain(retain, plan);
    // A mux condition is still read at the consumer. Only data operands of
    // a planned root or an already eliminated private node are covered.
    struct Coverage {
        std::size_t pending = 0;
        bool blocked = false;
        std::vector<OperationId> waiting;
    };
    std::unordered_map<OperationId, Coverage, core::OperationIdHash> coverage;
    coverage.reserve(candidates.size());
    for (const auto op : candidates) coverage.try_emplace(op);
    std::size_t pendingUses = 0, blocked = 0;
    for (const auto op : candidates) {
        auto& entry = coverage.at(op);
        const auto users = graph_.valueUsers(graph_.opResults(op)[0]);
        entry.blocked = materialized.contains(op) || leafElisions_.contains(op) || users.empty();
        if (entry.blocked) { ++blocked; continue; }
        for (const auto& use : users) {
            if (executionOwner(use.operation) != executionOwner(op) || !dataUse(use.operation, use.operandIndex)) {
                entry.blocked = true;
            } else if (!leafPlans_.contains(use.operation) && !leafElisions_.contains(use.operation)) {
                const auto user = coverage.find(use.operation);
                if (user == coverage.end() || materialized.contains(use.operation)) entry.blocked = true;
                else {
                    ++entry.pending; ++pendingUses;
                    // Keep one reverse edge per operand use, including duplicates.
                    user->second.waiting.push_back(op);
                }
            }
        }
        blocked += entry.blocked;
    }
    std::vector<OperationId> ready;
    ready.reserve(candidates.size());
    for (const auto op : candidates) {
        const auto& entry = coverage.at(op);
        if (!entry.blocked && !entry.pending) ready.push_back(op);
    }
    timing_.mark("leaf-elision-worklist-built", {{"scanned", candidates.size()}, {"pending_uses", pendingUses},
        {"blocked", blocked}, {"ready", ready.size()}});
    for (std::size_t first = 0; first < ready.size(); ++first) {
        const auto op = ready[first];
        leafElisions_.insert(op);
        for (const auto producer : coverage.at(op).waiting) {
            auto& entry = coverage.at(producer);
            if (--entry.pending == 0 && !entry.blocked) ready.push_back(producer);
        }
    }
    timing_.mark("leaf-elision-worklist-done", {{"scanned", candidates.size()}, {"queued", ready.size()},
        {"elisions", leafElisions_.size()}});
}

void CpuStEmitContext::emitLeaves(std::vector<Code>& code, const std::string& destination, const LogicalType& target,
                                const LeafPlan& plan, const std::string& offset) {
    const auto leaf = leafType(target);
    const auto count = plan.width / leaf.width;
    if (plan.kind == LeafPlan::Kind::Source) {
        const auto type = graph_.valueLogicalType(plan.source);
        const auto source = readSource(plan.source);
        if (count == 1) {
            const auto value = type.shape.empty() ? "static_cast<std::uint64_t>(" + clean(source, type) + ")" :
                clean(row(source, type.shape, "0"), leafType(type));
            code.push_back(Code::line(row(destination, target.shape, offset) + " = " + clean(value, leaf) + ";"));
            return;
        }
        const auto i = temporary("std::size_t", "leaf_index");
        const auto value = type.shape.empty() ?
            "(static_cast<std::uint64_t>(" + clean(source, type) + ") >> (" + i + " * " + std::to_string(leaf.width) + "))" :
            clean(row(source, type.shape, i), leafType(type));
        code.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(count) + "; ++" + i + ")", {
            Code::line(row(destination, target.shape, "(" + offset + "+" + i + ")") + " = " + clean(value, leaf) + ";")
        }));
    } else if (plan.kind == LeafPlan::Kind::Constant) {
        const auto type = graph_.valueLogicalType(plan.source);
        const auto value = bits(attr(graph_.valueDef(plan.source), "constValue"), type.width, type.isSigned);
        for (int64_t first = 0; first < count;) {
            const auto image = value.slice((first + 1) * leaf.width - 1, first * leaf.width);
            int64_t last = first + 1;
            while (last < count && value.slice((last + 1) * leaf.width - 1, last * leaf.width).getRawPtr()[0] == image.getRawPtr()[0]) ++last;
            const auto text = literal(image, leaf);
            if (last == first + 1)
                code.push_back(Code::line(row(destination, target.shape, "(" + offset + "+" + std::to_string(first) + ")") + " = " + text + ";"));
            else {
                const auto i = temporary("std::size_t", "leaf_index");
                code.push_back(Code::block("for (" + i + " = " + std::to_string(first) + "; " + i + " < " + std::to_string(last) + "; ++" + i + ")", {
                    Code::line(row(destination, target.shape, "(" + offset + "+" + i + ")") + " = " + text + ";")
                }));
            }
            first = last;
        }
    } else if (plan.kind == LeafPlan::Kind::Concat) {
        int64_t first = 0;
        for (const auto& input : plan.inputs) {
            emitLeaves(code, destination, target, input, "(" + offset + "+" + std::to_string(first) + ")");
            first += input.width / leaf.width;
        }
    } else if (plan.kind == LeafPlan::Kind::Repeat) {
        if (plan.width == plan.inputs[0].width) {
            emitLeaves(code, destination, target, plan.inputs[0], offset);
            return;
        }
        const auto i = temporary("std::size_t", "leaf_index");
        std::vector<Code> body;
        emitLeaves(body, destination, target, plan.inputs[0], "(" + offset + "+" + i + "*" + std::to_string(plan.inputs[0].width / leaf.width) + ")");
        code.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(plan.width / plan.inputs[0].width) + "; ++" + i + ")", std::move(body)));
    } else {
        const auto condition = temporary("bool", "condition");
        code.push_back(Code::line(condition + " = static_cast<bool>(" + readSource(plan.source) + ");"));
        std::vector<Code> yes, no;
        emitLeaves(yes, destination, target, plan.inputs[0], offset);
        emitLeaves(no, destination, target, plan.inputs[1], offset);
        // Each branch is a standalone statement, including when the text
        // writer moves them to separate bounded helpers. Sample once.
        code.push_back(Code::block("if (" + condition + ")", std::move(yes)));
        code.push_back(Code::block("if (!" + condition + ")", std::move(no)));
    }
}

ValueId CpuStEmitContext::arrayView(ValueId value) const {
    // Follow only equal-width views inside this execution boundary. Stored
    // scalar values are snapshots and must not be replaced by a fresh read.
    for (;;) {
        if (!graph_.valueShape(value).empty()) return value;
        if (storage_.contains(value)) return {};
        const auto producer = graph_.valueDef(value);
        if (!producer || graph_.opKind(producer) != ::wolvrix::lib::dialect::grh::op::assign) return {};
        value = graph_.opOperands(producer)[0];
    }
}

bool CpuStEmitContext::viewOnly(ValueId value) {
    if (const auto found = viewOnly_.find(value); found != viewOnly_.end()) return found->second;
    viewOnly_[value] = false;
    if (!graph_.valueShape(value).empty() || storage_.contains(value) || graph_.valueIsOutput(value)) return false;
    const auto source = arrayView(value);
    if (!source) return false;
    const auto width = graph_.valueLogicalType(source).leafWidth();
    for (const auto& user : graph_.valueUsers(value)) {
        if (graph_.opKind(user.operation) != ::wolvrix::lib::dialect::grh::op::assign) return false;
        const auto target = graph_.opResults(user.operation)[0];
        const auto type = graph_.valueLogicalType(target);
        if (type.shape.empty() ? !viewOnly(target) : type.leafWidth() != width) return false;
    }
    viewOnly_[value] = true;
    return true;
}

void CpuStEmitContext::activate(std::vector<Code>& code, const Destinations& destinations,
                               std::optional<std::size_t> current, const std::string& changed,
                               std::string_view activity) {
    std::map<std::size_t, std::uint32_t> masks;
    std::uint64_t localMask = 0;
    for (const auto target : destinations) {
        if (current && target <= *current) throw std::logic_error("CPU activation contradicts Compute topological order");
        const auto localBits = computeActivationBytes_ * 8;
        if (current && !computeActivationFlags_.empty() && target / localBits == *current / localBits)
            localMask |= std::uint64_t{1} << (target % localBits);
        else masks[target / 8] |= std::uint32_t{1} << (target % 8);
    }
    if (localMask) {
        usesComputeActivationFlags_ = true;
        const auto width = std::to_string(computeActivationBytes_ * 8);
        const auto bits = "UINT" + width + "_C(" + std::to_string(localMask) + ")";
        const auto value = changed.empty() ? bits : "static_cast<std::uint" + width + "_t>(-" + changed + ") & " + bits;
        code.push_back(Code::line(computeActivationFlags_ + " |= " + value + ";"));
    }
    for (const auto& [word, mask] : masks) {
        const auto bits = "UINT8_C(" + std::to_string(mask) + ")";
        const auto value = changed.empty() ? bits : "static_cast<std::uint8_t>(-" + changed + ") & " + bits;
        code.push_back(Code::line(std::string(activity) + "[" + std::to_string(word) + "] |= " + value + ";"));
    }
}

void CpuStEmitContext::markShadows(std::vector<Code>& code, const Destinations& destinations,
                                  const std::string& changed, std::optional<std::size_t> excluded) {
    std::map<std::size_t, std::uint64_t> masks;
    for (const auto target : destinations) {
        if (target != excluded) masks[target / 64] |= std::uint64_t{1} << (target % 64);
    }
    for (const auto& [word, mask] : masks) {
        const auto bits = "UINT64_C(" + std::to_string(mask) + ")";
        const auto value = changed.empty() ? bits : "static_cast<std::uint64_t>(-" + changed + ") & " + bits;
        code.push_back(Code::line("commit_shadow_dirty_bits[" + std::to_string(word) + "] |= " + value + ";"));
    }
}

void CpuStEmitContext::markOwnerShadows(std::vector<Code>& code, std::size_t owner) {
    if (shadowCommit_) markShadows(code, ownerShadows_.at(owner));
}

void CpuStEmitContext::markSiblingShadows(std::vector<Code>& code, OperationId state,
                                         std::optional<std::size_t> current) {
    const auto found = stateShadows_.find(state);
    if (found == stateShadows_.end()) return;
    if (found->second.size() <= siblingShadowInlineLimit_) {
        markShadows(code, found->second, {}, current);
        return;
    }
    std::string consumed = "static_cast<std::size_t>(-1)";
    if (const auto split = splitSiblingWords_.find(state); split != splitSiblingWords_.end()) {
        if (current && found->second.contains(*current)) {
            const auto& words = split->second;
            const auto entry = std::lower_bound(words.begin(), words.end(), *current / 64);
            consumed = std::to_string(static_cast<std::size_t>(entry - words.begin()) * 64 + *current % 64);
        }
    } else if (current) {
        consumed = std::to_string(*current);
    }
    code.push_back(Code::line(siblingShadowName(state) + "(" + consumed + ");"));
}

void CpuStEmitContext::buildSiblingShadowFunctions() {
    for (const auto state : states_) {
        const auto found = stateShadows_.find(state);
        if (found == stateShadows_.end() || found->second.size() <= siblingShadowInlineLimit_) continue;
        std::map<std::size_t, std::uint64_t> masks;
        for (const auto slot : found->second) masks[slot / 64] |= std::uint64_t{1} << (slot % 64);
        Function function{siblingShadowName(state), "std::size_t consumed"};
        if (unrollSiblingMarking_ && masks.size() >= 400 && maxLines_ >= 16) {
            auto& words = splitSiblingWords_[state];
            words.reserve(masks.size());
            std::string indices = "static constexpr std::size_t words[] = {";
            for (const auto& [word, mask] : masks) {
                words.push_back(word);
                indices += std::to_string(word) + ", ";
            }
            indices += "0};";
            function.locals = {{"std::size_t", "consumed", "{}", true},
                               {"std::uint64_t*", "consumed_word"},
                               {"std::uint64_t", "consumed_mask"},
                               {"std::uint64_t", "previous"}};
            function.body.push_back(Code::block("", {
                Code::line(std::move(indices)),
                Code::line("const auto entry = std::min(@consumed@ / 64, std::size(words) - 1);"),
                Code::line("@consumed_word@ = &commit_shadow_dirty_bits[words[entry]];"),
                Code::line("@consumed_mask@ = static_cast<std::uint64_t>(entry < std::size(words) - 1) << (@consumed@ % 64);")}));
            function.body.push_back(Code::line("@previous@ = *@consumed_word@ & @consumed_mask@;"));
            for (const auto& [word, mask] : masks) {
                function.body.push_back(Code::line("commit_shadow_dirty_bits[" + std::to_string(word) +
                    "] |= UINT64_C(" + std::to_string(mask) + ");"));
            }
            // Commit consumes dirty words only after this helper returns. Keep
            // any pre-existing current bit while publishing the other bits.
            function.body.push_back(Code::line("*@consumed_word@ = (*@consumed_word@ & ~@consumed_mask@) | @previous@;"));
            ++unrolledSiblingStates_;
            addFunction(std::move(function));
            continue;
        }
        std::string table = "static constexpr ShadowWordMask masks[] = {";
        for (const auto& [word, mask] : masks)
            table += "{" + std::to_string(word) + ", UINT64_C(" + std::to_string(mask) + ")}, ";
        table += "};";
        function.body.push_back(Code::line(std::move(table)));
        // The static mask table belongs to this function. Keep both loops with it.
        if (splitSiblingMarking_ && masks.size() >= 400 && maxLines_ >= 16) {
            auto& words = splitSiblingWords_[state];
            words.reserve(masks.size());
            for (const auto& entry : masks) words.push_back(entry.first);
            function.locals = {{"std::size_t", "consumed", "{}", true}, {"std::size_t", "split"}};
            function.body.push_back(Code::line("@split@ = std::min(@consumed@ / 64, std::size(masks));"));
            function.body.push_back(Code::block("for (std::size_t i = 0; i < @split@; ++i)", {
                Code::line("commit_shadow_dirty_bits[masks[i].word] |= masks[i].mask;")}));
            function.body.push_back(Code::block("if (@split@ < std::size(masks))", {
                Code::line("commit_shadow_dirty_bits[masks[@split@].word] |= masks[@split@].mask & ~(UINT64_C(1) << (@consumed@ % 64));"),
                Code::block("for (std::size_t i = @split@ + 1; i < std::size(masks); ++i)", {
                    Code::line("commit_shadow_dirty_bits[masks[i].word] |= masks[i].mask;")})}));
        } else {
            function.body.push_back(Code::line("mark_commit_siblings(masks, consumed);"));
            if (restoreConsumedSiblingBit_) ++restoredSiblingStates_;
        }
        addFunction(std::move(function));
    }
}

void CpuStEmitContext::publishActivations(std::vector<Code>& code, ValueId id, const std::string& changed) {
    const auto current = ordinal_.find(owner_);
    if (const auto found = fanout_.find(id); found != fanout_.end()) {
        if (!found->second.empty()) changePublications_.insert(id);
        activate(code, found->second, current == ordinal_.end() ? std::nullopt : std::optional(current->second), changed);
    }
    if (const auto found = shadowFanout_.find(id); found != shadowFanout_.end()) markShadows(code, found->second, changed);
}

void CpuStEmitContext::activateState(std::vector<Code>& code, OperationId state,
                                    std::span<const uint64_t> writtenIndices) {
    statePublications_.insert(state);
    const auto readers = arrayReaders_.find(state);
    if (!writtenIndices.empty() && readers != arrayReaders_.end()) {
        Destinations overlap;
        for (const auto& [owner, indices] : readers->second) {
            const auto common = std::min(indices.size(), writtenIndices.size());
            const auto matches = std::equal(indices.begin(), indices.begin() + common, writtenIndices.begin(),
                [](const auto read, auto written) { return !read || *read == written; });
            if (matches) overlap.insert(owner);
        }
        activate(code, overlap);
    } else {
        activate(code, stateFanout_[state]);
    }
    if (const auto found = commitStateSamples_.find(state); found != commitStateSamples_.end()) {
        const auto slot = found->second.slot;
        code.push_back(Code::line("commit_state_sample_dirty_bits[" + std::to_string(slot / 64) +
            "] |= UINT64_C(" + std::to_string(std::uint64_t{1} << (slot % 64)) + ");"));
    }
}

void CpuStEmitContext::publishWriterEnables(std::vector<Code>& code, ValueId id, const std::string& source) {
    const auto found = writerEnableBits_.find(id);
    if (found == writerEnableBits_.end()) return;
    std::map<std::size_t, std::uint64_t> masks;
    for (const auto bit : found->second) masks[bit / 64] |= std::uint64_t{1} << (bit % 64);
    for (const auto& [wordIndex, mask] : masks) {
        const auto word = "writer_enable_words[" + std::to_string(wordIndex) + "]";
        const auto bits = "UINT64_C(" + std::to_string(mask) + ")";
        code.push_back(Code::line(word + " = (" + word + " & ~" + bits + ") | (" + source + " ? " + bits + " : UINT64_C(0));"));
    }
}

void CpuStEmitContext::notifyMonitors(std::vector<Code>& code, ValueId id) {
    const auto found = monitorSubscribers_.find(id);
    if (found == monitorSubscribers_.end()) return;
    const auto active = fieldRef(kSystemState, "active_monitor_site");
    const auto pending = fieldRef(kSystemState, "monitor_report_pending");
    for (const auto op : found->second)
        code.push_back(Code::line(pending + " |= " + active + " == " + outputTaskAddress(op) + ";"));
}

bool CpuStEmitContext::operationIsElided(OperationId op) const {
    const auto kind = graph_.opKind(op);
    if (::wolvrix::lib::dialect::grhsim::isWriter(kind) || identityElisions_.contains(op) || leafElisions_.contains(op)) return true;
    const auto results = graph_.opResults(op);
    return kind == ::wolvrix::lib::dialect::grh::op::assign && results.size() == 1 && viewOnly_.at(results[0]);
}
bool CpuStEmitContext::scalarPublication(ValueId id) const {
    if (!storage_.contains(id) || writerEnableBits_.contains(id) || monitorSubscribers_.contains(id)) return false;
    const auto type = graph_.valueLogicalType(id);
    return type.kind == core::ValueType::Logic && type.domain == core::LogicDomain::TwoState &&
        type.shape.empty();
}
void CpuStEmitContext::beginPublications(std::vector<Code>& code, const std::vector<OperationId>& ops) {
    // An external call or string allocation can leave an owner before its
    // activation flush. Keep every publication in such owners immediate.
    for (const auto op : ops) {
        if (core::operationEffect(graph_, op) == core::OpEffect::External) return;
        for (const auto value : graph_.opOperands(op))
            if (graph_.valueLogicalType(value).kind == core::ValueType::String) return;
        for (const auto value : graph_.opResults(op))
            if (graph_.valueLogicalType(value).kind == core::ValueType::String) return;
    }
    groupPublications_ = true;
    // Count actual publication sites, using the same elisions as operation().
    // Group only publications with exactly the same runtime subscribers.
    for (const auto op : ops) {
        if (operationIsElided(op)) continue;
        const auto results = graph_.opResults(op);
        if (results.size() != 1 || !scalarPublication(results[0])) continue;
        const auto key = publicationKey(results[0]);
        if (!key.readers->empty() || !key.shadows->empty()) ++publicationGroups_[key].expected;
    }
    for (auto& [key, group] : publicationGroups_) {
        if (group.expected < 2) continue;
        group.dirty = temporary("bool", "publication_changed");
        ++publicationAggregationGroups_;
        publicationAggregationSites_ += group.expected;
        // This ordered assignment also initializes flags shared by chunks.
        code.push_back(Code::line(group.dirty + " = false;"));
    }
}
void CpuStEmitContext::finishPublications(std::vector<Code>& code) {
    if (!groupPublications_) return;
    for (const auto& [key, group] : publicationGroups_) {
        if (group.emitted != group.expected)
            throw std::logic_error("CPU publication group site count mismatch in " + function_->name);
        if (group.dirty.empty()) continue;
        std::vector<Code> changed;
        const auto dirty = branchlessPublications_ ? group.dirty : std::string{};
        activate(changed, *key.readers, ordinal_.at(owner_), dirty);
        markShadows(changed, *key.shadows, dirty);
        if (branchlessPublications_)
            code.insert(code.end(), std::make_move_iterator(changed.begin()), std::make_move_iterator(changed.end()));
        else code.push_back(Code::block("if (" + group.dirty + ")", std::move(changed)));
    }
}
void CpuStEmitContext::publish(std::vector<Code>& code, ValueId id, const std::string& source) {
    const auto destination = storage_.contains(id) ? storage_.at(id) : read(id);
    if (!storage_.contains(id)) { copy(code, destination, graph_.valueLogicalType(id), source, graph_.valueLogicalType(id)); return; }
    if (owner_ == Key{"event"} && ::wolvrix::lib::dialect::grhsim::isFire(graph_, id)) {
        // An event pulse activates its consumers when asserted, including
        // consecutive asserted rounds. Data users observe actual changes.
        std::vector<Code> changed;
        notifyMonitors(changed, id);
        publishActivations(changed, id);
        if (!changed.empty()) code.push_back(Code::block("if (" + destination + " != " + source + ")", std::move(changed)));
        copy(code, destination, graph_.valueLogicalType(id), source, graph_.valueLogicalType(id));
        publishWriterEnables(code, id, destination);
        std::vector<Code> triggered;
        if (const auto subscribers = eventSubscribers_.find(id); subscribers != eventSubscribers_.end()) {
            pulsePublications_.insert(id);
            activate(triggered, subscribers->second);
        }
        if (!triggered.empty()) code.push_back(Code::block("if (" + source + ")", std::move(triggered)));
        return;
    }
    const auto type = graph_.valueLogicalType(id);
    const auto compare = [&]() {
        if (!branchlessPublications_) return destination + " != " + source;
        return "((" + destination + " ^ " + source + ") != 0)";
    };
    const auto key = publicationKey(id);
    const bool hasReaders = !key.readers->empty();
    const bool hasShadows = !key.shadows->empty();
    if (hasReaders) changePublications_.insert(id);
    if (groupPublications_ && scalarPublication(id) && (hasReaders || hasShadows)) {
        const auto found = publicationGroups_.find(key);
        if (found == publicationGroups_.end())
            throw std::logic_error("CPU publication group has an unexpected site in " + function_->name);
        auto& group = found->second;
        ++group.emitted;
        if (!group.dirty.empty()) {
            // Compare before the original-position copy, then flush once at
            // the end of this nonthrowing Compute supernode.
            code.push_back(Code::line(group.dirty + " |= " + compare() + ";"));
            copy(code, destination, type, source, type);
            return;
        }
    }
    if (branchlessPublications_ && type.kind != core::ValueType::String && !monitorSubscribers_.contains(id)) {
        if (!hasReaders && !hasShadows) {
            copy(code, destination, type, source, type);
            return;
        }
        const auto changed = temporary("bool", "boundary_changed", id);
        code.push_back(Code::line(changed + " = " + (scalarPublication(id) ? compare() : destination + " != " + source) + ";"));
        copy(code, destination, type, source, type);
        publishActivations(code, id, changed);
        return;
    }
    std::vector<Code> changed;
    copy(changed, destination, graph_.valueLogicalType(id), source, graph_.valueLogicalType(id));
    publishWriterEnables(changed, id, destination);
    notifyMonitors(changed, id);
    publishActivations(changed, id);
    code.push_back(Code::block("if (" + destination + " != " + source + ")", std::move(changed)));
}

std::string CpuStEmitContext::fireExpression(ValueId value) {
    if (const auto found = fireExpressions_.find(value); found != fireExpressions_.end()) return found->second;
    const auto producer = graph_.valueDef(value);
    const auto kind = graph_.opKind(producer);
    const auto args = graph_.opOperands(producer);
    std::string result;
    if (kind == ::wolvrix::lib::dialect::grhsim::op::edgeDetect) result = read(value);
    else if (kind == ::wolvrix::lib::dialect::grh::op::constant) result = bits(attr(producer, "constValue"), 1, false).getRawPtr()[0] ? "true" : "false";
    else if (kind == ::wolvrix::lib::dialect::grh::op::assign) result = fireExpression(args[0]);
    else if (kind == ::wolvrix::lib::dialect::grh::op::bitOr) result = "(" + fireExpression(args[0]) + " || " + fireExpression(args[1]) + ")";
    else throw std::invalid_argument("CPU fire has an invalid producer");
    fireExpressions_.emplace(value, result);
    return result;
}

std::string CpuStEmitContext::pack(std::vector<Code>& code, const std::string& source, const LogicalType& type, const std::string& destination) {
    if (type.shape.empty()) return source;
    if (compactNextArrays_ && type.width == type.leafWidth()) {
        code.push_back(Code::line(destination + " = " + clean(row(source, type.shape, "0"), leafType(type)) + ";"));
        return destination;
    }
    code.push_back(Code::line(destination + " = 0;"));
    if (packedArrayImage(type)) {
        // Match the legacy contiguous little-endian array route. Moving the
        // whole _BitInt once per element makes this conversion quadratic.
        code.push_back(Code::line("static_assert(sizeof(" + source + ") == " + std::to_string(type.width / 8) + ");"));
        code.push_back(Code::line("std::memcpy(&(" + destination + "), &(" + source + "), " + std::to_string(type.width / 8) + ");"));
        return destination;
    }
    const auto i = temporary("std::size_t", "leaf_index");
    code.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(type.width / type.leafWidth()) + "; ++" + i + ")", {
        Code::line(destination + " |= static_cast<" + unsignedType(type.width) + ">(" + clean(row(source, type.shape, i), leafType(type)) + ") << (" + i + " * " + std::to_string(type.leafWidth()) + ");")
    }));
    return destination;
}
std::string CpuStEmitContext::packed(ValueId id, std::vector<Code>& code, bool addressable) {
    const auto type = graph_.valueLogicalType(id);
    if (type.shape.empty()) {
        if (!addressable) return readSource(id);
        if (compactBoundaries_ && constantSources_.contains(id) && !storage_.contains(id)) {
            const auto slot = temporary(cppType(type), "literal_argument", id);
            code.push_back(Code::line(slot + " = " + readSource(id) + ";"));
            return slot;
        }
        return read(id);
    }
    const auto producer = graph_.valueDef(id);
    if (!addressable && type.kind == core::ValueType::Logic && producer && graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::constant) {
        auto packedType = scalarType(type); packedType.isSigned = false;
        // Constants are immutable; concatenating their cleaned leaf patterns
        // is their original normalized bit pattern, with no signed host cast.
        return literal(bits(attr(producer, "constValue"), type.width, type.isSigned), packedType);
    }
    // Task arguments are packed inside each call's guard. A later call can
    // run even when an earlier call did not initialize its packed argument.
    if (!addressable) {
        if (const auto found = packedNames_.find(id); found != packedNames_.end()) return found->second;
    }
    // Cache the first packed image within the generated function.
    const auto packedName = packedPrefix(id) + std::to_string(temporary_++);
    const auto destination = local(unsignedType(type.width), packedName, "{}", "packed bit image of " + valueName(id));
    if (!addressable) packedNames_.emplace(id, destination);
    pack(code, read(id), type, destination);
    return destination;
}
void CpuStEmitContext::unpack(std::vector<Code>& code, const std::string& destination, const LogicalType& type,
                             const std::string& scalar, int64_t sourceWidth) {
    if (type.shape.empty()) { code.push_back(Code::line(destination + " = " + clean(scalar, type) + ";")); return; }
    if (compactNextArrays_ && type.width == type.leafWidth()) {
        code.push_back(Code::line(row(destination, type.shape, "0") + " = " + clean(scalar, leafType(type)) + ";"));
        return;
    }
    if (packedArrayImage(type) && sourceWidth >= type.width) {
        code.push_back(Code::line("static_assert(sizeof(" + destination + ") == " + std::to_string(type.width / 8) + ");"));
        code.push_back(Code::line("std::memcpy(&(" + destination + "), &(" + scalar + "), " + std::to_string(type.width / 8) + ");"));
        return;
    }
    if (type.kind == core::ValueType::Logic && type.domain == core::LogicDomain::TwoState &&
        !type.isSigned && type.leafWidth() == 1 && type.width > 64 && sourceWidth >= type.width) {
        // Keep the scalar reference in the loop so chunk liveness preserves
        // its lifetime when the loop moves to a helper.
        const auto bytes = "reinterpret_cast<const unsigned char*>(&(" + scalar + "))";
        const auto i = temporary("std::size_t", "leaf_index");
        code.push_back(Code::line("static_assert(__CHAR_BIT__ == 8);"));
        code.push_back(Code::line("static_assert(sizeof(" + scalar + ") == " +
            std::to_string((sourceWidth + 63) / 64 * 8) + ");"));
        code.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(type.width) + "; ++" + i + ")", {
            Code::line(row(destination, type.shape, i) + " = ((" + bytes + "[" + i + " / 8] >> (" + i + " % 8)) & 1u) != 0;")
        }));
        return;
    }
    const auto i = temporary("std::size_t", "leaf_index");
    code.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(type.width / type.leafWidth()) + "; ++" + i + ")", {
        Code::line(row(destination, type.shape, i) + " = " + clean("(" + scalar + ") >> (" + i + " * " + std::to_string(type.leafWidth()) + ")", leafType(type)) + ";")
    }));
}
void CpuStEmitContext::copy(std::vector<Code>& code, const std::string& destination, const LogicalType& target,
                           const std::string& source, const LogicalType& sourceType) {
    if (target == sourceType) { code.push_back(Code::line(destination + " = " + source + ";")); return; }
    if (target.shape.empty() && sourceType.shape.empty()) {
        code.push_back(Code::line(destination + " = " + convert(source, sourceType, target) + ";")); return;
    }
    if (target.width == sourceType.width && target.leafWidth() == sourceType.leafWidth()) {
        if (target.width == target.leafWidth()) {
            code.push_back(Code::line(row(destination, target.shape, "0") + " = " +
                convert(row(source, sourceType.shape, "0"), leafType(sourceType), leafType(target)) + ";"));
            return;
        }
        const auto i = temporary("std::size_t", "leaf_index");
        code.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(target.width / target.leafWidth()) + "; ++" + i + ")", {
            Code::line(row(destination, target.shape, i) + " = " + convert(row(source, sourceType.shape, i), leafType(sourceType), leafType(target)) + ";")
        })); return;
    }
    const auto scalar = sourceType.shape.empty() ? source : pack(code, source, sourceType, temporary(unsignedType(sourceType.width), "packed_source"));
    unpack(code, destination, target, scalar, sourceType.width);
}

std::string CpuStEmitContext::expression(OperationId op, ValueId result, std::vector<Code>& code) {
    const auto kind = graph_.opKind(op);
    const auto args = graph_.opOperands(op);
    const auto type = scalarType(graph_.valueLogicalType(result));
    const auto a = [&](std::size_t i) { return packed(args[i], code); };
    const auto t = [&](std::size_t i) { return scalarType(graph_.valueLogicalType(args[i])); };
    const auto c = [&](std::size_t i) { return convert(a(i), t(i), type); };
    const auto number = [&](std::string_view name) { return ::wolvrix::lib::core::readAttribute<int64_t>(graph_, op, name).value(); };
    const auto staticSlice = [&](ValueId value, int64_t offset, int64_t width) -> std::optional<std::string> {
        const auto sourceType = graph_.valueLogicalType(value);
        if (sourceType.kind != core::ValueType::Logic || offset < 0 || width <= 0 ||
            width > sourceType.width || offset > sourceType.width - width) return std::nullopt;
        const auto leaf = leafType(sourceType);
        const auto start = sourceType.shape.empty() ? offset : offset % leaf.width;
        // Large bit arrays retain the compact pack route rather than emit
        // thousands of repeated leaf expressions for a whole-array window.
        constexpr int64_t maxWindowLeaves = 32;
        if (!sourceType.shape.empty() &&
            (offset + width - 1) / leaf.width - offset / leaf.width >= maxWindowLeaves) return std::nullopt;
        auto target = scalarType(sourceType); target.width = width; target.isSigned = false;
        const auto saved = readSource(value);
        const auto fragment = [&](int64_t index, int64_t shift) {
            const auto source = sourceType.shape.empty() ? saved :
                row(saved, sourceType.shape, std::to_string(index));
            return "(static_cast<" + unsignedType(leaf.width) + ">(" + clean(source, leaf) +
                ") >> " + std::to_string(shift) + ")";
        };
        // Array row zero contains the least significant leaf. Keep the saved
        // view and mask each leaf's semantic width before an unsigned shift.
        if (width <= leaf.width - start) return clean(fragment(offset / leaf.width, start), target);
        std::vector<std::string> pieces;
        const auto container = unsignedType(std::max<int64_t>(64, width));
        for (int64_t consumed = 0; consumed < width;) {
            const auto position = offset + consumed;
            const auto shift = position % leaf.width;
            auto piece = "static_cast<" + container + ">(" + fragment(position / leaf.width, shift) + ")";
            if (consumed) piece = "(" + piece + " << " + std::to_string(consumed) + ")";
            pieces.push_back(std::move(piece));
            consumed += std::min(width - consumed, leaf.width - shift);
        }
        // Balance the expression without allocating a source-width packed
        // temporary. Only the leaves intersecting the requested window load.
        while (pieces.size() > 1) {
            std::vector<std::string> merged;
            for (std::size_t i = 0; i < pieces.size(); i += 2)
                merged.push_back(i + 1 == pieces.size() ? std::move(pieces[i]) :
                    "(" + pieces[i] + " | " + pieces[i + 1] + ")");
            pieces = std::move(merged);
        }
        return clean(pieces.front(), target);
    };
    static const std::map<OperationKind, std::string> binary{
        {::wolvrix::lib::dialect::grh::op::add, "+"}, {::wolvrix::lib::dialect::grh::op::sub, "-"}, {::wolvrix::lib::dialect::grh::op::mul, "*"},
        {::wolvrix::lib::dialect::grh::op::bitAnd, "&"}, {::wolvrix::lib::dialect::grh::op::bitOr, "|"}, {::wolvrix::lib::dialect::grh::op::bitXor, "^"},
        {::wolvrix::lib::dialect::grh::op::logicAnd, "&&"}, {::wolvrix::lib::dialect::grh::op::logicOr, "||"}
    };
    if (const auto found = binary.find(kind); found != binary.end()) {
        if (type.kind == core::ValueType::Real) {
            if (kind != ::wolvrix::lib::dialect::grh::op::add && kind != ::wolvrix::lib::dialect::grh::op::sub && kind != ::wolvrix::lib::dialect::grh::op::mul)
                throw std::invalid_argument("Unsupported CPU Real operation");
            return "(" + a(0) + found->second + a(1) + ")";
        }
        const bool logical = kind == ::wolvrix::lib::dialect::grh::op::logicAnd || kind == ::wolvrix::lib::dialect::grh::op::logicOr;
        // Promote narrow operands before arithmetic to avoid signed C++ integer
        // promotion and keep unsigned overflow at the semantic result width.
        const auto lhs = logical ? a(0) : "static_cast<" + unsignedType(std::max(type.width, 64)) + ">(" + c(0) + ")";
        const auto rhs = logical ? a(1) : "static_cast<" + unsignedType(std::max(type.width, 64)) + ">(" + c(1) + ")";
        return "(" + lhs + found->second + rhs + ")";
    }
    if (kind == ::wolvrix::lib::dialect::grh::op::bitNot || kind == ::wolvrix::lib::dialect::grh::op::logicNot) return "(" + std::string(kind == ::wolvrix::lib::dialect::grh::op::bitNot ? "~" : "!") + a(0) + ")";
    if (kind == ::wolvrix::lib::dialect::grh::op::bitXnor) return "~(" + c(0) + "^" + c(1) + ")";
    const auto select = [&](const std::string& condition, const std::string& yes, const std::string& no) {
        if (type.kind == core::ValueType::Logic && type.width <= 64 && graph_.valueShape(result).empty())
            return "numeric_select(" + condition + ", " + yes + ", " + no + ")";
        return "(" + condition + " ? " + yes + " : " + no + ")";
    };
    if (kind == ::wolvrix::lib::dialect::grh::op::mux) return select(a(0), c(1), c(2));
    static const std::map<OperationKind, std::string> compare{
        {::wolvrix::lib::dialect::grh::op::eq, "=="}, {::wolvrix::lib::dialect::grh::op::ne, "!="}, {::wolvrix::lib::dialect::grh::op::caseEq, "=="},
        {::wolvrix::lib::dialect::grh::op::caseNe, "!="}, {::wolvrix::lib::dialect::grh::op::wildcardEq, "=="}, {::wolvrix::lib::dialect::grh::op::wildcardNe, "!="},
        {::wolvrix::lib::dialect::grh::op::lt, "<"}, {::wolvrix::lib::dialect::grh::op::le, "<="}, {::wolvrix::lib::dialect::grh::op::gt, ">"}, {::wolvrix::lib::dialect::grh::op::ge, ">="}
    };
    if (const auto found = compare.find(kind); found != compare.end()) {
        if (t(0).kind != core::ValueType::Logic) return "(" + a(0) + found->second + a(1) + ")";
        const auto width = std::max(t(0).width, t(1).width);
        auto target = t(0); target.width = width; target.isSigned = t(0).isSigned && t(1).isSigned;
        const auto extend = [&](std::size_t i) {
            const auto text = convert(a(i), t(i), target);
            return target.isSigned ? signedValue(text, width) : "static_cast<" + unsignedType(width) + ">(" + text + ")";
        };
        return "(" + extend(0) + found->second + extend(1) + ")";
    }
    if (kind == ::wolvrix::lib::dialect::grh::op::div || kind == ::wolvrix::lib::dialect::grh::op::mod) {
        if (type.kind == core::ValueType::Real) return "(" + a(0) + (kind == ::wolvrix::lib::dialect::grh::op::div ? "/" : "%") + a(1) + ")";
        const auto lhs = "static_cast<" + unsignedType(std::max(type.width, 64)) + ">(" + c(0) + ")";
        const auto rhs = "static_cast<" + unsignedType(std::max(type.width, 64)) + ">(" + c(1) + ")";
        if (!t(0).isSigned || !t(1).isSigned)
            return "(" + rhs + " == 0 ? 0 : " + lhs + (kind == ::wolvrix::lib::dialect::grh::op::div ? "/" : "%") + rhs + ")";
        const auto negativeLhs = "(" + signedValue(c(0), type.width) + "<0)";
        const auto negativeRhs = "(" + signedValue(c(1), type.width) + "<0)";
        const auto magnitudeLhs = "(" + negativeLhs + " ? ((0-" + lhs + ")&" + mask(type.width) + ") : " + lhs + ")";
        const auto magnitudeRhs = "(" + negativeRhs + " ? ((0-" + rhs + ")&" + mask(type.width) + ") : " + rhs + ")";
        const auto magnitude = "(" + magnitudeLhs + (kind == ::wolvrix::lib::dialect::grh::op::div ? "/" : "%") + magnitudeRhs + ")";
        const auto negative = kind == ::wolvrix::lib::dialect::grh::op::div ? "(" + negativeLhs + "!=" + negativeRhs + ")" : negativeLhs;
        return "(" + rhs + " == 0 ? 0 : (" + negative + " ? 0-" + magnitude + " : " + magnitude + "))";
    }
    if (kind == ::wolvrix::lib::dialect::grh::op::shl || kind == ::wolvrix::lib::dialect::grh::op::lShr || kind == ::wolvrix::lib::dialect::grh::op::aShr) {
        const auto amount = "static_cast<" + unsignedType(t(1).width) + ">(" + a(1) + ")";
        const auto source = a(0);
        const auto converted = convert(source, t(0), type);
        const auto shifted = kind == ::wolvrix::lib::dialect::grh::op::aShr ? signedValue(converted, type.width) :
            "static_cast<" + unsignedType(std::max(type.width, 64)) + ">(" + converted + ")";
        const auto overflow = kind == ::wolvrix::lib::dialect::grh::op::aShr ? "(" + shifted + "<0 ? " + mask(type.width) + " : 0)" : "0";
        auto guardWidth = type.width;
        if (kind == ::wolvrix::lib::dialect::grh::op::lShr && !type.isSigned && type.width < 64) {
            const auto literal = constantSources_.find(args[0]);
            // A zero-extended constant naturally shifts to zero at its logical
            // width. Guard the uint64 container instead: Clang 22 can fail
            // instruction selection for vectorized narrow constant selects.
            if (literal != constantSources_.end() && source == literal->second) guardWidth = 64;
        }
        return "(" + amount + ">=" + std::to_string(guardWidth) + " ? " + overflow + " : (" + shifted +
            (kind == ::wolvrix::lib::dialect::grh::op::shl ? " << " : " >> ") + "static_cast<std::size_t>(" + amount + ")))";
    }
    if (kind >= ::wolvrix::lib::dialect::grh::op::reduceAnd && kind <= ::wolvrix::lib::dialect::grh::op::reduceXnor) {
        const auto raw = a(0); const auto width = t(0).width;
        if (kind == ::wolvrix::lib::dialect::grh::op::reduceAnd || kind == ::wolvrix::lib::dialect::grh::op::reduceNand)
            return "(" + raw + (kind == ::wolvrix::lib::dialect::grh::op::reduceAnd ? "==" : "!=") + mask(width) + ")";
        if (kind == ::wolvrix::lib::dialect::grh::op::reduceOr || kind == ::wolvrix::lib::dialect::grh::op::reduceNor)
            return "(" + raw + (kind == ::wolvrix::lib::dialect::grh::op::reduceOr ? "!=0)" : "==0)");
        std::string parity = "__builtin_parityll(static_cast<std::uint64_t>(" + raw + "))";
        for (int64_t shift = 64; shift < width; shift += 64)
            parity = "(" + parity + "^__builtin_parityll(static_cast<std::uint64_t>((" + raw + ")>>" + std::to_string(shift) + ")))";
        return kind == ::wolvrix::lib::dialect::grh::op::reduceXor ? parity : "!(" + parity + ")";
    }
    if (kind == ::wolvrix::lib::dialect::grh::op::concat || kind == ::wolvrix::lib::dialect::grh::op::replicate) {
        if (kind == ::wolvrix::lib::dialect::grh::op::replicate && t(0).width == 1) return "(0-static_cast<" + unsignedType(std::max(type.width, 64)) + ">(" + a(0) + "))";
        const auto count = kind == ::wolvrix::lib::dialect::grh::op::concat ? args.size() : std::size_t(number("rep"));
        std::vector<std::pair<std::string, int64_t>> terms;
        terms.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const auto index = kind == ::wolvrix::lib::dialect::grh::op::concat ? i : 0;
            terms.emplace_back("static_cast<" + unsignedType(type.width) + ">(" + a(index) + ")", t(index).width);
        }
        // Keep native wide expressions, but bound parser/AST depth for large
        // concats. A left fold over XS's 1216 inputs overflows Clang's stack.
        while (terms.size() > 1) {
            std::size_t next = 0;
            for (std::size_t i = 0; i < terms.size(); i += 2) {
                if (i + 1 == terms.size()) terms[next++] = std::move(terms[i]);
                else {
                    const auto width = terms[i].second + terms[i + 1].second;
                    auto text = "((" + terms[i].first + " << " + std::to_string(terms[i + 1].second) + ") | " + terms[i + 1].first + ")";
                    terms[next++] = {std::move(text), width};
                }
            }
            terms.resize(next);
        }
        return terms.empty() ? "((" + unsignedType(type.width) + ")0)" : std::move(terms[0].first);
    }
    if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic || kind == ::wolvrix::lib::dialect::grh::op::sliceDynamic) {
        if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic && !graph_.valueLogicalType(args[0]).shape.empty())
            if (const auto selected = staticSlice(args[0], number("sliceStart"), type.width)) return *selected;
        const auto offset = kind == ::wolvrix::lib::dialect::grh::op::sliceStatic ? std::to_string(number("sliceStart")) :
            "static_cast<" + unsignedType(t(1).width) + ">(" + a(1) + ")";
        const auto sourceType = graph_.valueLogicalType(args[0]);
        if (kind == ::wolvrix::lib::dialect::grh::op::sliceDynamic && !sourceType.shape.empty() && type.width == 1) {
            const auto leaf = leafType(sourceType);
            const auto index = "static_cast<std::size_t>(" + offset + ")";
            const auto source = row(readSource(args[0]), sourceType.shape, "(" + index + " / " + std::to_string(leaf.width) + ")");
            // Preserve the saved array view. Check the full-width unsigned
            // offset before narrowing it, including the packed padding bits.
            const auto selected = "(static_cast<" + unsignedType(leaf.width) + ">(" + clean(source, leaf) +
                ") >> (" + index + " % " + std::to_string(leaf.width) + "))";
            return "((" + offset + ") >= " + std::to_string(sourceType.width) + " ? 0 : (" + selected + " & 1))";
        }
        const auto source = a(0);
        const auto container = t(0).width <= 64 ? 64 : (t(0).width + 63) / 64 * 64;
        // Narrow extraction from wide storage retains the measured aligned
        // word-window route instead of materializing the full shifted object.
        const auto shifted = type.width <= 64 && t(0).width > 64 ?
            "(static_cast<unsigned __int128>(" + source + " >> (static_cast<std::size_t>(" + offset + ")&~std::size_t(63))) >> (static_cast<std::size_t>(" + offset + ")&63))" :
            "(static_cast<" + unsignedType(container) + ">(" + source + ") >> static_cast<std::size_t>(" + offset + "))";
        return "((" + offset + ") >= " + std::to_string(container) + " ? 0 : " + shifted + ")";
    }
    throw std::invalid_argument("CPU operation is not implemented: " + std::string(core::toString(kind)) + " at " + std::string(graph_.getOperation(op).symbolText()));
}

CpuStEmitContext::GuardedWrite CpuStEmitContext::planGuardedWrite(const std::vector<OperationId>& ops) const {
    if (!guardWriteArguments_) return {};
    GuardedWrite plan;
    for (const auto op : ops) {
        if (core::operationEffect(graph_, op) != core::OpEffect::External) continue;
        if (plan.task || graph_.opKind(op) != dialect::grhsim::op::systemTask || attr(op, "name") != "write")
            return {};
        plan.task = op;
    }
    if (!plan.task) return {};

    const auto narrowLogic = [&](ValueId id) {
        const auto type = graph_.valueLogicalType(id);
        return type.kind == core::ValueType::Logic && type.domain == core::LogicDomain::TwoState &&
            type.shape.empty() && type.width <= 64;
    };
    std::unordered_set<OperationId, core::OperationIdHash> selected;
    // The reverse topological walk encounters every potential consumer first.
    // Include a producer only when every use can move into the same guard.
    for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
        const auto op = *it;
        const auto kind = graph_.opKind(op);
        const auto results = graph_.opResults(op);
        if (results.size() != 1 || core::operationEffect(graph_, op) != core::OpEffect::Pure ||
            kind == dialect::grh::op::constant || kind == dialect::grhsim::op::systemFunction ||
            operationIsElided(op) || leafPlans_.contains(op))
            continue;
        const auto result = results.front();
        if (storage_.contains(result) || graph_.valueIsOutput(result) || snapshotViews_.contains(result) ||
            monitorSubscribers_.contains(result) ||
            !narrowLogic(result) || !std::ranges::all_of(graph_.opOperands(op), narrowLogic))
            continue;
        const auto users = graph_.valueUsers(result);
        if (users.empty() || !std::ranges::all_of(users, [&](const auto& user) {
                return user.operation == plan.task ? user.operandIndex >= 2 : selected.contains(user.operation);
            })) continue;
        selected.insert(op);
        plan.arguments.push_back(op);
    }
    std::reverse(plan.arguments.begin(), plan.arguments.end());
    return plan;
}

std::unordered_map<OperationId, CpuStEmitContext::ArrayWriterGroup, core::OperationIdHash>
CpuStEmitContext::planArrayWriterGroups(const std::vector<OperationId>& ops, GuardedOperations& guarded) {
    std::unordered_map<OperationId, ArrayWriterGroup, core::OperationIdHash> groups;
    if (!prioritizeArrayWriters_) return groups;
    const auto indexFor = [&](OperationId op) {
        const auto kind = graph_.opKind(op);
        const bool masked = kind == dialect::grhsim::op::registerWriteArrayMaskPort;
        if (kind != dialect::grhsim::op::registerWriteArrayPort && !masked) return ArrayWriterGroup{};
        const auto args = graph_.opOperands(op);
        const auto state = dialect::grhsim::writerTarget(graph_, op);
        const auto type = dialect::grh::stateLogicalType(graph_, state);
        const auto dataIndex = args.size() - (masked ? 2 : 1);
        ArrayWriterGroup row;
        row.state = state;
        int64_t width = type.width;
        for (std::size_t axis = 0; axis < dataIndex - 2; ++axis) {
            const auto value = boundedSimulationConstantIndex(graph_, args[2 + axis]);
            if (!value || *value >= static_cast<uint64_t>(type.shape[axis])) return ArrayWriterGroup{};
            row.indices.push_back(*value);
            width /= type.shape[axis];
        }
        if (row.indices.empty()) return ArrayWriterGroup{};
        if (masked) {
            const auto mask = args.back();
            const auto def = graph_.valueDef(mask);
            if (!def || graph_.opKind(def) != dialect::grh::op::constant ||
                graph_.valueWidth(mask) != width || !graph_.valueShape(mask).empty() ||
                bits(attr(def, "constValue"), width, graph_.valueSigned(mask)).countOnes() != width)
                return ArrayWriterGroup{};
        }
        return row;
    };
    std::unordered_map<OperationId, std::size_t, core::OperationIdHash> position;
    position.reserve(ops.size());
    ArrayWriterGroup row;
    std::size_t nextBegin = 0;
    const auto finish = [&] {
        if (row.writers.size() >= 2) {
            const auto last = row.writers.back().op;
            // topological() orders all writers of this state by writerOrder.
            std::reverse(row.writers.begin(), row.writers.end());
            groups.emplace(last, std::move(row));
        }
        row = {};
    };
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const auto op = ops[i];
        position.emplace(op, i);
        const auto effect = core::operationEffect(graph_, op);
        const bool explicitOrder = core::readAttribute<int64_t>(graph_, op, "grhsim.effectOrder").has_value();
        if (effect != core::OpEffect::Pure || mayInterruptCompute(op) || explicitOrder) {
            auto candidate = explicitOrder ? ArrayWriterGroup{} : indexFor(op);
            if (!candidate.state || candidate.state != row.state || candidate.indices != row.indices) {
                finish();
                candidate.begin = nextBegin;
                row = std::move(candidate);
            }
            if (row.state) row.writers.push_back({op, {}, {}});
            nextBegin = i + 1;
        }
    }
    finish();
    if (groups.empty()) return groups;

    const auto scalar = [&](ValueId id) {
        const auto type = graph_.valueLogicalType(id);
        return type.kind == core::ValueType::Logic && type.shape.empty();
    };
    const auto collect = [&](ValueId root, OperationId writer, std::size_t begin,
                             std::vector<OperationId>& cone) {
        std::vector<std::pair<ValueId, OperationId>> pending{{root, writer}};
        while (!pending.empty()) {
            const auto [value, consumer] = pending.back();
            pending.pop_back();
            const auto producer = graph_.valueDef(value);
            const auto found = position.find(producer);
            if (found == position.end() || found->second < begin || guarded.contains(producer) ||
                core::operationEffect(graph_, producer) != core::OpEffect::Pure ||
                graph_.opKind(producer) == dialect::grh::op::constant ||
                graph_.opKind(producer) == dialect::grhsim::op::systemFunction ||
                graph_.opResults(producer).size() != 1 || operationIsElided(producer) ||
                core::readAttribute<int64_t>(graph_, producer, "grhsim.effectOrder") ||
                storage_.contains(value) || snapshotViews_.contains(value) || graph_.valueIsOutput(value) ||
                monitorSubscribers_.contains(value) || !scalar(value))
                continue;
            const auto users = graph_.valueUsers(value);
            if (users.size() != 1 || users.front().operation != consumer) continue;
            const auto args = graph_.opOperands(producer);
            if (!std::ranges::all_of(args, scalar)) continue;
            cone.push_back(producer);
            for (const auto input : args) pending.emplace_back(input, producer);
        }
        std::ranges::sort(cone, {}, [&](OperationId op) { return position.at(op); });
        guarded.insert(cone.begin(), cone.end());
    };
    for (auto& [anchor, group] : groups) {
        ++arrayWriterGroups_;
        groupedArrayWriters_ += group.writers.size();
        for (auto& writer : group.writers) {
            const auto args = graph_.opOperands(writer.op);
            const auto masked = graph_.opKind(writer.op) == dialect::grhsim::op::registerWriteArrayMaskPort;
            // A bitmapped enable is already published by an eager producer.
            if (!writerEnableOrdinal_.contains(writer.op)) collect(args[1], writer.op, group.begin, writer.enable);
            collect(args[args.size() - (masked ? 2 : 1)], writer.op, group.begin, writer.data);
            guardedArrayWriterOperations_ += writer.enable.size() + writer.data.size();
            if (writer.op != anchor) guarded.insert(writer.op);
        }
    }
    return groups;
}

void CpuStEmitContext::emitArrayWriterGroup(std::vector<Code>& code, const ArrayWriterGroup& group) {
    std::vector<Code> chain;
    for (auto it = group.writers.rbegin(); it != group.writers.rend(); ++it) {
        const auto& entry = *it;
        std::vector<Code> selected, test;
        for (const auto op : entry.data) operation(selected, op);
        writer(selected, entry.op, false, {}, group.indices);
        for (const auto op : entry.enable) operation(test, op);
        test.push_back(Code::conditional(writerEnable(entry.op), std::move(selected), std::move(chain)));
        chain = std::move(test);
    }
    if (alignArrayWriterChunks_) {
        ++alignedArrayWriterGroups_;
        function_->omitProvenLocalInit = true;
        code.push_back(Code::block("", std::move(chain)));
    } else {
        code.insert(code.end(), std::make_move_iterator(chain.begin()), std::make_move_iterator(chain.end()));
    }
}

void CpuStEmitContext::emitComputeOperations(std::vector<Code>& code, const std::vector<OperationId>& ops,
                                            const GuardedWrite& guardedWrite) {
    GuardedOperations guarded(guardedWrite.arguments.begin(), guardedWrite.arguments.end());
    const auto arrayWriters = planArrayWriterGroups(ops, guarded);
    const auto emit = [&](OperationId op) {
        if (const auto group = arrayWriters.find(op); group != arrayWriters.end())
            emitArrayWriterGroup(code, group->second);
        else if (op == guardedWrite.task) operation(code, op, guardedWrite.arguments);
        else operation(code, op);
    };
    if (!privateMuxRegionsEnabled_) {
        for (const auto op : ops) if (!guarded.contains(op)) emit(op);
        return;
    }
    const auto numericScalar = [&](ValueId value) {
        const auto type = graph_.valueLogicalType(value);
        return type.kind == core::ValueType::Logic && type.shape.empty();
    };
    using MuxArms = std::array<std::vector<OperationId>, 2>;
    std::unordered_map<OperationId, MuxArms, core::OperationIdHash> regions;
    const auto isWhen = [&](OperationId op) {
        return graph_.opKind(op) == dialect::grh::op::mux &&
            core::readAttribute<bool>(graph_, op, "firrtl.when").value_or(false);
    };
    struct WhenGroup {
        std::unordered_set<core::SemanticId> nodes;
        std::size_t unnamed = 0;
        std::size_t size() const { return nodes.size() + unnamed; }
    };
    std::unordered_map<ValueId, WhenGroup, core::ValueIdHash> whenGroups;
    for (const auto op : ops) {
        if (!isWhen(op) || operationIsElided(op)) continue;
        const auto args = graph_.opOperands(op);
        if (!std::all_of(args.begin(), args.end(), numericScalar)) continue;
        auto& group = whenGroups[args.front()];
        const auto nodes = graph_.opSemanticIds(op);
        if (nodes.empty()) ++group.unnamed;
        else group.nodes.insert(nodes.begin(), nodes.end());
    }
    const auto scalarMux = [&](OperationId mux) {
        return graph_.opKind(mux) == dialect::grh::op::mux && !operationIsElided(mux) &&
            !leafPlans_.contains(mux) && !guarded.contains(mux) &&
            numericScalar(graph_.opResults(mux).front()) &&
            std::ranges::all_of(graph_.opOperands(mux), numericScalar);
    };
    const auto collectArms = [&](OperationId mux, bool promoting) {
        const auto args = graph_.opOperands(mux);
        MuxArms arms;
        for (std::size_t arm = 0; arm < arms.size(); ++arm) {
            std::vector<std::pair<ValueId, OperationId>> pending{{args[arm + 1], mux}};
            while (!pending.empty()) {
                const auto [value, consumer] = pending.back();
                pending.pop_back();
                const auto producer = graph_.valueDef(value);
                if (!producer || executionOwner(producer) != owner_ ||
                    core::operationEffect(graph_, producer) != core::OpEffect::Pure ||
                    graph_.opKind(producer) == dialect::grh::op::constant ||
                    graph_.opKind(producer) == dialect::grhsim::op::systemFunction ||
                    graph_.opResults(producer).size() != 1 || operationIsElided(producer) ||
                    storage_.contains(value) || snapshotViews_.contains(value) ||
                    graph_.valueIsOutput(value) || !numericScalar(value))
                    continue;
                const bool nestedMux = graph_.opKind(producer) == dialect::grh::op::mux;
                if (nestedMux && (!nestedPrivateMuxRegions_ || promoting)) continue;
                if ((nestedPrivateMuxRegions_ || promoting || !arrayWriters.empty()) &&
                    (guarded.contains(producer) || leafPlans_.contains(producer) ||
                     monitorSubscribers_.contains(value)))
                    continue;
                if (promoting && core::readAttribute<int64_t>(graph_, producer, "grhsim.effectOrder"))
                    continue;
                const auto users = graph_.valueUsers(value);
                if (users.size() != 1 || users[0].operation != consumer) continue;
                const auto inputs = graph_.opOperands(producer);
                // Keep pack temporaries out of conditional regions. The
                // normal emitter caches them for the rest of the SuperNode.
                if (!std::all_of(inputs.begin(), inputs.end(), numericScalar)) continue;
                if (nestedMux && regions.contains(producer)) {
                    // Keep the nested arm's private producers in their existing guards.
                    pending.emplace_back(inputs.front(), producer);
                } else {
                    for (const auto input : inputs) pending.emplace_back(input, producer);
                }
                arms[arm].push_back(producer);
            }
        }
        return arms;
    };
    const auto analyzeMux = [&](OperationId mux) {
        if (!scalarMux(mux)) return;
        const bool firrtlWhen = isWhen(mux);
        if (firrtlWhen && whenGroups.at(graph_.opOperands(mux).front()).size() <= privateMuxThreshold_) return;
        auto arms = collectArms(mux, false);
        const auto guardedCount = arms[0].size() + arms[1].size();
        if (!guardedCount || (!firrtlWhen && guardedCount <= privateMuxThreshold_)) return;
        for (auto& arm : arms) {
            std::reverse(arm.begin(), arm.end());
            guarded.insert(arm.begin(), arm.end());
        }
        regions.emplace(mux, std::move(arms));
        ++privateMuxRegions_;
        privateMuxGuardedOps_ += guardedCount;
        privateMuxMaxNodes_ = std::max(privateMuxMaxNodes_, guardedCount);
    };
    if (nestedPrivateMuxRegions_) {
        // Analyze inner muxes first so the enclosing region retains their arm guards.
        for (const auto op : ops) analyzeMux(op);
    } else {
        for (auto it = ops.rbegin(); it != ops.rend(); ++it) analyzeMux(*it);
    }
    const auto emitRegion = [&](const auto& self, std::vector<Code>& code, OperationId op) -> void {
        const auto found = regions.find(op);
        if (found == regions.end()) {
            operation(code, op);
            return;
        }
        OperationScope origin(currentOperation_, op);
        CodeOrigin annotation{code, code.size(), "o" + std::to_string(op.index), operationDescription(op)};
        countOperation(code, op);
        const auto args = graph_.opOperands(op);
        const auto id = graph_.opResults(op).front();
        const auto type = graph_.valueLogicalType(id);
        const auto destination = storage_.contains(id) ? temporary(cppType(type), "computed", id) : read(id);
        std::array<std::vector<Code>, 2> branches;
        for (std::size_t arm = 0; arm < branches.size(); ++arm) {
            auto& branch = branches[arm];
            for (const auto producer : found->second[arm]) self(self, branch, producer);
            const auto source = args[arm + 1];
            copy(branch, destination, type, readSource(source), graph_.valueLogicalType(source));
        }
        code.push_back(Code::conditional(readSource(args[0]), std::move(branches[0]), std::move(branches[1])));
        if (storage_.contains(id)) publish(code, id, destination);
    };
    const auto emitTopLevel = [&](OperationId op) {
        if (op == guardedWrite.task || arrayWriters.contains(op)) emit(op);
        else emitRegion(emitRegion, code, op);
    };
    if (!fusePrivateMuxRegions_) {
        for (const auto op : ops) if (!guarded.contains(op)) emitTopLevel(op);
        return;
    }

    // Keep the baseline regions intact. Inspect additional arm producers
    // speculatively, and only suppress eager emission for an accepted group.
    std::vector<OperationId> ordered;
    for (const auto op : ops)
        if (!guarded.contains(op) &&
            (dialect::grhsim::isWriter(graph_.opKind(op)) || !operationIsElided(op)))
            ordered.push_back(op);
    std::unordered_map<OperationId, std::size_t, core::OperationIdHash> positions;
    positions.reserve(ordered.size());
    for (std::size_t i = 0; i < ordered.size(); ++i) positions.emplace(ordered[i], i);

    std::vector<ValueId> conditions(ordered.size());
    std::vector<std::size_t> anchors(ordered.size(), ordered.size());
    std::unordered_map<OperationId, MuxArms, core::OperationIdHash> trialArms;
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        const auto mux = ordered[i];
        if (!scalarMux(mux) || core::readAttribute<int64_t>(graph_, mux, "grhsim.effectOrder")) continue;
        conditions[i] = graph_.opOperands(mux).front();
        anchors[i] = i;
        if (regions.contains(mux)) continue;
        auto arms = collectArms(mux, true);
        for (auto& arm : arms) {
            std::ranges::sort(arm, {}, [&](OperationId op) { return positions.at(op); });
            for (const auto producer : arm) anchors[positions.at(producer)] = i;
        }
        trialArms.emplace(mux, std::move(arms));
    }

    // A group occupies one interval in the original order. Going backward
    // makes a producer a barrier if its Mux falls beyond the nearest barrier.
    // Other operations, effects and a change of condition all end an interval.
    std::vector<std::size_t> groupEnds(ordered.size());
    std::size_t groupEnd = ordered.size();
    for (std::size_t i = ordered.size(); i-- > 0;) {
        if (i + 1 < ordered.size() && conditions[anchors[i] == ordered.size() ? i : anchors[i]] !=
            conditions[anchors[i + 1] == ordered.size() ? i + 1 : anchors[i + 1]])
            groupEnd = i + 1;
        if (anchors[i] < groupEnd) groupEnds[i] = groupEnd;
        else groupEnd = i;
    }

    struct GroupMember {
        OperationId mux;
        std::array<std::span<const OperationId>, 2> arms;
    };
    const auto emitGroup = [&](ValueId condition, const std::vector<GroupMember>& members) {
        const auto guard = temporary("bool", "mux_region_condition", condition);
        code.push_back(Code::line(guard + " = static_cast<bool>(" + readSource(condition) + ");"));
        std::array<std::vector<Code>, 2> branches;
        for (const auto& member : members) {
            const auto mux = member.mux;
            OperationScope origin(currentOperation_, mux);
            const auto args = graph_.opOperands(mux);
            const auto result = graph_.opResults(mux).front();
            const auto type = graph_.valueLogicalType(result);
            const auto destination = storage_.contains(result) ? temporary(cppType(type), "computed", result) : read(result);
            std::vector<Code> count, publication;
            countOperation(count, mux);
            if (storage_.contains(result)) publish(publication, result, destination);
            for (std::size_t arm = 0; arm < branches.size(); ++arm) {
                auto& branch = branches[arm];
                CodeOrigin annotation{branch, branch.size(), "o" + std::to_string(mux.index), operationDescription(mux)};
                branch.insert(branch.end(), count.begin(), count.end());
                for (const auto producer : member.arms[arm]) emitRegion(emitRegion, branch, producer);
                const auto source = args[arm + 1];
                branch.push_back(Code::line(destination + " = " +
                    convert(readSource(source), graph_.valueLogicalType(source), type) + ";"));
                // A later Mux in the same arm may read this result. Register
                // the publication once, and emit it at that point in both arms.
                branch.insert(branch.end(), publication.begin(), publication.end());
            }
        }
        code.push_back(Code::conditional(guard, std::move(branches[0]), std::move(branches[1])));
        ++fusedPrivateMuxGroups_;
        fusedPrivateMuxes_ += members.size();
    };

    constexpr std::size_t minGroupSize = 2;
    std::vector<GroupMember> group;
    for (std::size_t begin = 0; begin < ordered.size();) {
        const auto end = groupEnds[begin];
        if (end == 0) {
            emitTopLevel(ordered[begin++]);
            continue;
        }
        std::size_t promoted = 0, cost = 0;
        group.clear();
        for (std::size_t i = begin; i < end; ++i) {
            if (anchors[i] != i) continue;
            const auto mux = ordered[i];
            if (const auto existing = regions.find(mux); existing != regions.end()) {
                const auto& arms = existing->second;
                group.push_back({mux, {arms[0], arms[1]}});
                cost += 1 + arms[0].size() + arms[1].size();
                continue;
            }
            const auto& arms = trialArms.at(mux);
            GroupMember member{mux, {}};
            for (std::size_t arm = 0; arm < arms.size(); ++arm) {
                const auto localStart = std::ranges::lower_bound(arms[arm], begin, {},
                    [&](OperationId op) { return positions.at(op); });
                member.arms[arm] = std::span(localStart, arms[arm].end());
            }
            cost += 1 + member.arms[0].size() + member.arms[1].size();
            ++promoted;
            group.push_back(member);
        }
        if (group.size() >= minGroupSize && (promoted == 0 || cost > privateMuxThreshold_)) {
            emitGroup(graph_.opOperands(group.front().mux).front(), group);
            promotedPrivateMuxGroups_ += promoted != 0;
            promotedPrivateMuxes_ += promoted;
        } else {
            // Rejected light Muxes and their producers keep normal emission.
            // Adjacent existing regions are still safe to fuse on their own.
            for (std::size_t i = begin; i < end;) {
                group.clear();
                auto next = i;
                while (next < end) {
                    const auto mux = ordered[next];
                    const auto existing = regions.find(mux);
                    if (existing == regions.end()) break;
                    const auto& arms = existing->second;
                    group.push_back({mux, {arms[0], arms[1]}});
                    ++next;
                }
                if (group.size() >= minGroupSize) {
                    emitGroup(conditions[i], group);
                    i = next;
                } else {
                    emitTopLevel(ordered[i++]);
                }
            }
        }
        begin = end;
    }
}

std::string CpuStEmitContext::privateMuxStats() const {
    std::ostringstream out;
    out << "{\n  \"schema\": \"grhsim-private-mux-regions.v2\",\n"
        << "  \"nonempty_regions\": " << privateMuxRegions_
        << ",\n  \"guarded_operations\": " << privateMuxGuardedOps_
        << ",\n  \"max_region_operations\": " << privateMuxMaxNodes_
        << ",\n  \"when_to_mux_bound\": " << privateMuxThreshold_;
    if (fusePrivateMuxRegions_)
        out << ",\n  \"fused_groups\": " << fusedPrivateMuxGroups_
            << ",\n  \"fused_muxes\": " << fusedPrivateMuxes_
            << ",\n  \"promoted_groups\": " << promotedPrivateMuxGroups_
            << ",\n  \"promoted_muxes\": " << promotedPrivateMuxes_;
    out << "\n}\n";
    return out.str();
}

void CpuStEmitContext::operation(std::vector<Code>& code, OperationId op,
                                std::span<const OperationId> guardedArguments) {
    OperationScope origin(currentOperation_, op);
    CodeOrigin annotation{code, code.size(), "o" + std::to_string(op.index), operationDescription(op)};
    const auto kind = graph_.opKind(op);
    const auto args = graph_.opOperands(op), results = graph_.opResults(op);
    if (singleClock_ && dialect::grhsim::isWriter(kind)) {
        writer(code, op, true, {});
        return;
    }
    if (operationIsElided(op)) return;
    countOperation(code, op);
    if (kind == ::wolvrix::lib::dialect::grhsim::op::systemTask) { task(code, op, guardedArguments); return; }
    if (kind == ::wolvrix::lib::dialect::grhsim::op::dpicCall) { dpi(code, op); return; }
    if (results.size() != 1) throw std::invalid_argument("CPU expects one result for compute/read operation");
    const auto id = results[0]; const auto type = graph_.valueLogicalType(id);
    if (const auto source = constantStrings_.find(id); source != constantStrings_.end()) {
        // Call at the original operation, not in hoisted local/frame initializers.
        // Each instance still publishes into its resettable boundary fields.
        if (storage_.contains(id)) publish(code, id, source->second + "()");
        else code.push_back(Code::line("(void)" + source->second + "();"));
        return;
    }
    const auto destination = storage_.contains(id) ? temporary(cppType(type), "computed", id) : read(id);
    const auto firstStatement = code.size();
    if (const auto plan = leafPlans_.find(op); plan != leafPlans_.end()) {
        emitLeaves(code, destination, type, plan->second);
    } else if (kind == ::wolvrix::lib::dialect::grh::op::constant) {
        if (type.kind == core::ValueType::String) code.push_back(Code::line(destination + " = " + quote(attr(op, "constValue")) + ";"));
        else if (type.kind == core::ValueType::Real) {
                const auto raw = graph_.getOperation(op).attr("constValue");
            const auto text = std::holds_alternative<double>(*raw) ? std::to_string(std::get<double>(*raw)) : std::get<std::string>(*raw);
            code.push_back(Code::line(destination + " = " + text + ";"));
        } else {
            const auto value = bits(attr(op, "constValue"), type.width, type.isSigned);
            if (type.shape.empty()) code.push_back(Code::line(destination + " = " + literal(value, type) + ";"));
            else {
                const auto element = leafType(type);
                for (int64_t i = 0; i < type.width / element.width; ++i)
                    code.push_back(Code::line(row(destination, type.shape, std::to_string(i)) + " = " + literal(value.slice((i + 1) * element.width - 1, i * element.width), element) + ";"));
            }
        }
    } else if (kind == ::wolvrix::lib::dialect::grh::op::assign) {
        const auto view = type.shape.empty() ? ValueId{} : arrayView(args[0]);
        const auto source = view && graph_.valueLogicalType(view).leafWidth() == type.leafWidth() ? view : args[0];
        // Packed array copies may take the source address for memcpy.
        // Keep their physical scalar source instead of an rvalue literal.
        const auto sourceType = graph_.valueLogicalType(source);
        const auto expression = compactBoundaries_ && sourceType.shape.empty() && !type.shape.empty()
            ? packed(source, code, true) : type.shape.empty() ? readSource(source) : read(source);
        copy(code, destination, type, expression, sourceType);
    }
    else if (compactNextArrays_ && kind == dialect::grh::op::mux && !type.shape.empty() &&
             type.width <= 64 && type.kind == core::ValueType::Logic &&
             graph_.valueLogicalType(args[1]) == type && graph_.valueLogicalType(args[2]) == type) {
        const auto condition = packed(args[0], code);
        const auto yes = readSource(args[1]);
        const auto no = readSource(args[2]);
        const auto leaf = leafType(type);
        if (type.width == leaf.width) {
            code.push_back(Code::line(row(destination, type.shape, "0") + " = " + convert(
                "(" + condition + " ? " + row(yes, type.shape, "0") + " : " + row(no, type.shape, "0") + ")",
                leaf, leaf) + ";"));
        } else {
            code.push_back(Code::line(destination + " = " + condition + " ? " + yes + " : " + no + ";"));
        }
        ++directArrayMuxes_;
    }
    else if (kind == ::wolvrix::lib::dialect::grh::op::arrayCreate) {
        int64_t first = 0;
        for (const auto arg : args) {
            const auto sourceType = graph_.valueLogicalType(arg);
            const auto rows = sourceType.width / sourceType.leafWidth();
            const auto i = temporary("std::size_t", "leaf_index");
            const auto source = readSource(arg);
            code.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(rows) + "; ++" + i + ")", {
                Code::line(row(destination, type.shape, "(" + i + "+" + std::to_string(first) + ")") + " = " +
                    convert(sourceType.shape.empty() ? source : row(source, sourceType.shape, i), leafType(sourceType), leafType(type)) + ";")
            })); first += rows;
        }
    } else if (kind == dialect::grh::op::combArrayUpdate) {
        const dialect::grh::CombArrayUpdateView updates(graph_, op);
        code.push_back(Code::line(destination + " = " + read(updates.base()) + ";"));
        for (const auto update : updates) {
            std::string condition = readSource(update.enable);
            std::string target = destination;
            for (std::size_t axis = 0; axis < update.indices.size(); ++axis) {
                const auto value = update.indices[axis];
                const auto index = "static_cast<" + unsignedType(graph_.valueWidth(value)) +
                    ">(" + readSource(value) + ")";
                condition += " && " + index + " < " + std::to_string(type.shape[axis]);
                target += "[static_cast<std::size_t>(" + index + ")]";
            }
            code.push_back(Code::block("if (" + condition + ")", {
                Code::line(target + " = " + readSource(update.data) + ";")
            }));
        }
    } else if (kind == ::wolvrix::lib::dialect::grh::op::registerReadPort || kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort || kind == ::wolvrix::lib::dialect::grh::op::latchReadPort) {
        const auto state = graph_.findOperation(attr(op, kind == ::wolvrix::lib::dialect::grh::op::latchReadPort ? "latchSymbol" : "regSymbol"));
        auto sourceType = dialect::grh::stateLogicalType(graph_, state);
        std::string source = stateRef(state), condition = "true";
        for (std::size_t i = 0; i < args.size(); ++i) {
            const auto index = "static_cast<" + unsignedType(graph_.valueWidth(args[i])) + ">(" + readSource(args[i]) + ")";
            condition += " && " + index + " < " + std::to_string(sourceType.shape[i]);
            source += "[static_cast<std::size_t>(" + index + ")]";
        }
        for (std::size_t i = 0; i < args.size(); ++i) sourceType.width /= sourceType.shape[i];
        sourceType.shape.erase(sourceType.shape.begin(), sourceType.shape.begin() + args.size());
        if (!args.empty()) {
            code.push_back(Code::line(destination + " = {};"));
            std::vector<Code> valid; copy(valid, destination, type, source, sourceType);
            code.push_back(Code::block("if (" + condition + ")", std::move(valid)));
        } else copy(code, destination, type, source, sourceType);
    } else if (kind == ::wolvrix::lib::dialect::grh::op::sliceArray) {
        const auto sourceType = graph_.valueLogicalType(args[0]);
        int64_t blocks = 1;
        for (std::size_t i = 1; i < args.size(); ++i) blocks *= sourceType.shape[i - 1];
        const auto index = temporary("std::size_t", "leaf_index");
        code.push_back(Code::line(index + " = 0;"));
        for (std::size_t i = 1; i < args.size(); ++i) {
            const auto raw = "static_cast<" + unsignedType(graph_.valueWidth(args[i])) + ">(" + readSource(args[i]) + ")";
            code.push_back(Code::line(index + " = (" + index + " >= " + std::to_string(blocks) + " || " + raw + " >= " + std::to_string(blocks) +
                ") ? " + std::to_string(blocks) + " : " + index + " * " + std::to_string(sourceType.shape[i - 1]) + " + static_cast<std::size_t>(" + raw + ");"));
        }
        code.push_back(Code::line(destination + " = {};"));
        const auto source = readSource(args[0]);
        std::vector<Code> valid;
        if (type.shape.empty()) valid.push_back(Code::line(destination + " = " + clean(row(source, sourceType.shape, index), type) + ";"));
        else {
            const auto i = temporary("std::size_t", "leaf_index"); const auto count = type.width / type.leafWidth();
            valid.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(count) + "; ++" + i + ")", {
                Code::line(row(destination, type.shape, i) + " = " + row(source, sourceType.shape, "(" + index + "*" + std::to_string(count) + "+" + i + ")") + ";")
            }));
        }
        code.push_back(Code::block("if (" + index + " < " + std::to_string(blocks) + ")", std::move(valid)));
    } else if (kind == ::wolvrix::lib::dialect::grhsim::op::edgeDetect) {
        const auto previous = fieldRef(kEdgeHistory, name(op)), current = read(args[0]);
        const auto mode = attr(op, "edge");
        const auto text = mode == "posedge" ? "(!" + previous + " && " + current + ")" : mode == "negedge" ? "(" + previous + " && !" + current + ")" : "(" + previous + " != " + current + ")";
        code.push_back(Code::line(destination + " = " + text + ";"));
        code.push_back(Code::line(previous + " = " + current + ";"));
    } else if (kind == ::wolvrix::lib::dialect::grhsim::op::systemFunction) {
        const auto name = attr(op, "name");
        if (name != "random" || !args.empty() || type.width > 32 || !type.shape.empty())
            throw std::invalid_argument("CPU system function is not implemented: " + name);
        // The held result is a semantic sample boundary, independent of chunking.
        std::vector<Code> sample;
        countOperation(sample, op, "effect");
        sample.push_back(Code::line(destination + " = " +
            clean("random_next(" + fieldRef(kSystemState, "random_generator") + ")", type) + ";"));
        publish(sample, id, destination);
        sample.push_back(Code::line(fieldRef(kSystemState, this->name(op)) + " = true;"));
        code.push_back(Code::block("if (!" + fieldRef(kSystemState, this->name(op)) + ")", std::move(sample)));
        return;
    } else {
        const auto text = expression(op, id, code);
        if (type.shape.empty()) code.push_back(Code::line(destination + " = " + clean(text, type) + ";"));
        else {
            const auto scalar = temporary(unsignedType(type.width), "packed_bits");
            code.push_back(Code::line(scalar + " = " + clean(text, scalarType(type)) + ";"));
            unpack(code, destination, type, scalar, type.width);
        }
    }
    if (function_->budgetByStatements && code.size() == firstStatement + 1 &&
        type.kind == core::ValueType::Logic && type.shape.empty() &&
        !storage_.contains(id) && destination.starts_with('@') &&
        core::operationEffect(graph_, op) == core::OpEffect::Pure &&
        code.back().text.starts_with(destination + " = ")) {
        code.back().foldableAssignment = true;
    }
    if (storage_.contains(id)) publish(code, id, destination);
}

std::string CpuStEmitContext::writerEnable(OperationId op) {
    if (const auto bit = writerEnableOrdinal_.find(op); bit != writerEnableOrdinal_.end())
        return "(writer_enable_words[" + std::to_string(bit->second / 64) +
            "] & UINT64_C(" + std::to_string(std::uint64_t{1} << (bit->second % 64)) + "))";
    const auto latch = graph_.opKind(op) == dialect::grhsim::op::latchWritePort;
    return readSource(graph_.opOperands(op)[latch ? 0 : 1]);
}

std::string CpuStEmitContext::nextStateWritten(OperationId state) {
    return local("bool", name(state) + "_next_written");
}

bool CpuStEmitContext::mayInterruptCompute(OperationId op) const {
    const auto hasString = [&](const auto& values) {
        return std::ranges::any_of(values, [&](ValueId value) {
            return graph_.valueType(value) == core::ValueType::String;
        });
    };
    return core::operationEffect(graph_, op) == core::OpEffect::External ||
        hasString(graph_.opOperands(op)) || hasString(graph_.opResults(op));
}

void CpuStEmitContext::enqueueNextCopy(std::vector<Code>& code, OperationId state) {
    code.push_back(Code::line("pending_next_copies_[pending_next_copy_count_++] = &" +
                             class_ + "::copy_next_" + std::to_string(nextOrdinals_.at(state)) + ";"));
    statePublications_.insert(state);
    if (inPlaceNextArrays_.empty() && !splitNextStates_.contains(state) && !rowNextStates_.contains(state))
        activate(code, stateFanout_[state], {}, {}, "next_active_bits");
}

void CpuStEmitContext::planScalarNextGroups(const std::vector<std::size_t>& lastOwners) {
    std::vector<std::vector<OperationId>> byOwner(computeOwners_.size());
    for (std::size_t i = 0; i < nextStates_.size(); ++i) {
        const auto state = nextStates_[i];
        const auto type = dialect::grh::stateLogicalType(graph_, state);
        if (!(groupScalarNext_ && type.shape.empty()) &&
            !smallNextArrays_.contains(state) && !bitmapNextArrays_.contains(state)) continue;
        // Split writers share the slot. Anchor its group to the last owner,
        // where the final value normally becomes known.
        byOwner[lastOwners[i]].push_back(state);
    }
    for (const auto& states : byOwner) {
        for (std::size_t i = 0; i < states.size(); i += scalarNextGroupSize) {
            const auto group = scalarNextGroups_.size();
            auto& members = scalarNextGroups_.emplace_back();
            const auto end = std::min(i + scalarNextGroupSize, states.size());
            for (auto j = i; j < end; ++j) {
                scalarNextSlots_.emplace(states[j], ScalarNextSlot{group, static_cast<std::uint8_t>(1u << (j - i))});
                members.push_back(states[j]);
            }
        }
    }
}

std::string CpuStEmitContext::scalarNextDirty(std::size_t group) const {
    return "scalar_next_dirty_[" + std::to_string(group) + "]";
}

std::string CpuStEmitContext::scalarNextChanged(OperationId state) const {
    const auto& slot = scalarNextSlots_.at(state);
    return "(" + scalarNextDirty(slot.group) + " & UINT8_C(" + std::to_string(slot.mask) + "))";
}

void CpuStEmitContext::writer(std::vector<Code>& code, OperationId op, bool enableTest,
                              std::optional<std::size_t> shadow, std::span<const uint64_t> constantIndices) {
    OperationScope origin(currentOperation_, op);
    CodeOrigin annotation{code, code.size(), "o" + std::to_string(op.index),
        "commit writer; " + operationDescription(op)};
    const auto kind = graph_.opKind(op);
    const auto args = graph_.opOperands(op);
    const auto state = dialect::grhsim::writerTarget(graph_, op);
    const auto type = dialect::grh::stateLogicalType(graph_, state);
    const auto element = leafType(type);
    const bool latch = kind == dialect::grhsim::op::latchWritePort;
    const bool masked = latch || kind == dialect::grhsim::op::registerWriteMaskPort ||
        kind == dialect::grhsim::op::registerWriteArrayMaskPort;
    const bool indexed = kind == dialect::grhsim::op::registerWriteArrayPort ||
        kind == dialect::grhsim::op::registerWriteArrayMaskPort;
    const auto dataIndex = args.size() - (masked ? 2 : 1);
    const auto dataType = graph_.valueLogicalType(args[dataIndex]);
    const auto value = [&](std::size_t i) { return readSource(args[i]); };
    auto condition = enableTest ? writerEnable(op) : std::string{};

    std::string start = "0";
    std::string outerIndex;
    int64_t count = type.width / element.width;
    for (std::size_t i = 0; indexed && i < dataIndex - 2 && constantIndices.empty(); ++i) {
        const auto index = "static_cast<" + unsignedType(graph_.valueWidth(args[2 + i])) + ">(" + value(2 + i) + ")";
        if (i == 0) outerIndex = index;
        if (!condition.empty()) condition += " && ";
        condition += index + " < " + std::to_string(type.shape[i]);
        count /= type.shape[i];
        start = "(" + start + " + static_cast<std::size_t>(" + index + ") * " + std::to_string(count) + ")";
    }
    if (!constantIndices.empty()) {
        uint64_t flatIndex = 0;
        for (std::size_t axis = 0; axis < constantIndices.size(); ++axis) {
            count /= type.shape[axis];
            flatIndex += constantIndices[axis] * count;
        }
        start = std::to_string(flatIndex);
        outerIndex = std::to_string(constantIndices.front());
    }
    std::vector<Code> body;
    countOperation(body, op, "writer-commit");
    body.push_back(Code::line("GRHSIM_PERF_COUNT(touchedWriteCount);"));
    const auto target = stateRef(state);
    std::vector<uint64_t> writtenIndices;
    if (!constantIndices.empty()) {
        writtenIndices.assign(constantIndices.begin(), constantIndices.end());
    } else if (indexed) {
        for (std::size_t axis = 0; axis < dataIndex - 2; ++axis) {
            const auto index = boundedSimulationConstantIndex(graph_, args[axis + 2]);
            if (!index || *index >= static_cast<uint64_t>(type.shape[axis])) {
                writtenIndices.clear();
                break;
            }
            writtenIndices.push_back(*index);
        }
    }
    const auto notify = [&](std::vector<Code>& destination) {
        activateState(destination, state, writtenIndices);
        markSiblingShadows(destination, state, shadow);
        destination.push_back(Code::line("*@needs_next_round@ = true;"));
    };
    const auto append = [&] {
        if (!condition.empty()) code.push_back(Code::block("if (" + condition + ")", std::move(body)));
        else code.insert(code.end(), std::make_move_iterator(body.begin()), std::make_move_iterator(body.end()));
    };
    if (!singleClock_ && !type.shape.empty() && !indexed && !masked && dataType.width == type.width) {
        // A packed-to-array copy can take the address of its scalar source.
        const auto data = args[dataIndex];
        auto source = read(data);
        if (dataType.shape.empty() && constantSources_.contains(data) && source == constantSources_.at(data)) {
            const auto addressable = temporary(cppType(dataType), "packed_write_operand");
            body.push_back(Code::line(addressable + " = " + source + ";"));
            source = addressable;
        }
        copy(body, target, type, source, dataType);
        notify(body);
        append();
        return;
    }

    const auto i = count == 1 ? std::string("0") : temporary("std::size_t", "leaf_index");
    const auto flatIndex = count == 1 ? start : "(" + start + " + " + i + ")";
    const auto current = type.shape.empty() ? target : row(target, type.shape, flatIndex);
    const bool inPlace = inPlaceNextArrays_.contains(state);
    const auto destination = !singleClock_ || inPlace ? current : type.shape.empty() ? nextStateRef(state) :
        row(nextStateRef(state), type.shape, flatIndex);
    const auto elementFrom = [&](const std::string& operand, const LogicalType& operandType, bool broadcast) {
        if (!operandType.shape.empty() && operandType.leafWidth() == element.width)
            return clean(row(operand, operandType.shape, broadcast ? "0" : i), element);
        const auto packed = operandType.shape.empty() ? operand :
            pack(body, operand, operandType, temporary(unsignedType(operandType.width), "packed_write_operand"));
        if (broadcast || count == 1) return clean(packed, element);
        return clean("(" + packed + ") >> (" + i + " * " + std::to_string(element.width) + ")", element);
    };
    const bool broadcast = kind == dialect::grhsim::op::registerFillPort && dataType.width == element.width;
    const auto payload = elementFrom(value(dataIndex), dataType, broadcast);
    auto replacement = payload;
    if (masked && constantIndices.empty()) {
        const auto mask = elementFrom(value(args.size() - 1), graph_.valueLogicalType(args.back()), false);
        replacement = clean("(" + destination + " & ~" + mask + ") | (" + payload + " & " + mask + ")", element);
    }
    if (!type.shape.empty() && (inPlace || rowNextStates_.contains(state) || smallNextArrays_.contains(state))) {
        if (const auto grouped = scalarNextSlots_.find(state); grouped != scalarNextSlots_.end()) {
            if (bitmapNextArrays_.contains(state)) {
                const auto rows = nextArrayRows(state);
                if (!indexed) {
                    body.push_back(Code::line(rows + ".full_dirty = true;"));
                } else if (const auto constant = boundedSimulationConstantIndex(graph_, args[2]);
                           constant && *constant < static_cast<std::uint64_t>(type.shape.front())) {
                    body.push_back(Code::line(rows + ".dirty[" + std::to_string(*constant / 64) + "] |= UINT64_C(" +
                        std::to_string(std::uint64_t{1} << (*constant % 64)) + ");"));
                    ++constantArrayRowMarks_;
                } else {
                    body.push_back(Code::line(rows + ".mark_row(static_cast<std::size_t>(" + outerIndex + "));"));
                }
            }
            const auto& slot = grouped->second;
            body.push_back(Code::line(scalarNextDirty(slot.group) + " |= UINT8_C(" +
                std::to_string(slot.mask) + ");"));
            statePublications_.insert(state);
        } else if (!inPlace) {
            // Mark before writing so the next Commit can recover the agenda.
            const auto mark = indexed ? ".mark_row(static_cast<std::size_t>(" + outerIndex + "))" : ".mark_full()";
            std::vector<Code> pending;
            enqueueNextCopy(pending, state);
            body.push_back(Code::block("if (" + nextArrayRows(state) + mark + ")", std::move(pending)));
        }
        auto write = Code::line(destination + " = " + replacement + ";");
        if (count == 1) body.push_back(std::move(write));
        else body.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(count) +
                                        "; ++" + i + ")", {std::move(write)}));
        if (inPlace) {
            statePublications_.insert(state);
            activate(body, stateFanout_[state], {}, {}, "next_active_bits");
        }
        // A later reset owner with unchanged inputs may need to override this
        // write, even if an earlier writer already queued the state for Commit.
        if (const auto reset = resetWakeOwners_.find(state); reset != resetWakeOwners_.end()) {
            const auto writerOwner = ordinal_.at(owner_);
            if (writerOwner < reset->second) activate(body, {reset->second}, writerOwner);
        }
    } else if (const auto scalar = scalarNextSlots_.find(state); scalar != scalarNextSlots_.end()) {
        const auto& slot = scalar->second;
        const auto dirty = scalarNextDirty(slot.group);
        body.push_back(Code::line(destination + " = " + replacement + ";"));
        const auto changed = destination + " != " + current;
        if (scalarNextGroups_[slot.group].size() == 1) {
            body.push_back(Code::line(dirty + " = " + changed + ";"));
        } else {
            const auto mask = "UINT8_C(" + std::to_string(slot.mask) + ")";
            body.push_back(Code::line(dirty + " = (" + dirty + " & ~" + mask + ") | "
                "(static_cast<std::uint8_t>(-(" + changed + ")) & " + mask + ");"));
        }
        if (resetWakeOwners_.contains(state)) body.push_back(Code::line(nextStateWritten(state) + " = true;"));
        statePublications_.insert(state);
    } else if (singleClock_) {
        std::vector<Code> assign;
        const bool shared = nextWriterCounts_[nextOrdinals_.at(state)] > 1;
        std::string changed;
        if (shared) {
            body.push_back(Code::line(nextStateWritten(state) + " = true;"));
            assign.push_back(Code::line(destination + " = " + replacement + ";"));
        } else {
            const auto next = temporary(cppType(element), "written_value");
            assign.push_back(Code::line(next + " = " + replacement + ";"));
            if (count == 1) {
                std::vector<Code> publish{Code::line(destination + " = " + next + ";")};
                enqueueNextCopy(publish, state);
                assign.push_back(Code::block("if (" + next + " != " + destination + ")", std::move(publish)));
            } else {
                changed = temporary("bool", "next_state_changed");
                body.push_back(Code::line(changed + " = false;"));
                // A single write visits each selected element once. The
                // untouched elements are equal, so fold into one state result.
                assign.push_back(Code::line(changed + " |= " + next + " != " + destination + ";"));
                assign.push_back(Code::line(destination + " = " + next + ";"));
            }
        }
        if (count == 1) {
            body.insert(body.end(), std::make_move_iterator(assign.begin()), std::make_move_iterator(assign.end()));
        } else {
            body.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(count) +
                                       "; ++" + i + ")", std::move(assign)));
        }
        if (!changed.empty()) {
            std::vector<Code> publish;
            enqueueNextCopy(publish, state);
            body.push_back(Code::block("if (" + changed + ")", std::move(publish)));
        }
    } else if (type.shape.empty()) {
        const auto next = temporary(cppType(element), "written_value");
        body.push_back(Code::line(next + " = " + replacement + ";"));
        std::vector<Code> changed{Code::line(destination + " = " + next + ";")};
        changed.push_back(Code::line("GRHSIM_PERF_COUNT(touchedScalarStateCount);"));
        notify(changed);
        body.push_back(Code::block("if (" + next + " != " + destination + ")", std::move(changed)));
    } else {
        auto write = Code::line(destination + " = " + replacement + ";");
        if (count == 1) body.push_back(std::move(write));
        else body.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(count) + "; ++" + i + ")", {std::move(write)}));
        notify(body);
    }
    append();
}

void CpuStEmitContext::dpi(std::vector<Code>& code, OperationId op) {
    const auto imported = graph_.findOperation(attr(op, "targetImportSymbol"));
    const auto directions = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, imported, "argsDirection").value();
    const auto widths = ::wolvrix::lib::core::readAttribute<std::vector<int64_t>>(graph_, imported, "argsWidth").value();
    const auto signs = ::wolvrix::lib::core::readAttribute<std::vector<bool>>(graph_, imported, "argsSigned").value();
    const auto kinds = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, imported, "argsType").value_or(std::vector<std::string>(directions.size(), "logic"));
    const auto args = graph_.opOperands(op), results = graph_.opResults(op);
    const bool returned = ::wolvrix::lib::core::readAttribute<bool>(graph_, imported, "hasReturn").value_or(false);
    const auto dpiType = [](const LogicalType& type) { return type.kind == core::ValueType::Logic && type.width == 1 ? "std::uint8_t" : cppType(type); };
    const auto symbol = identifier(graph_.getOperation(imported).symbolText());
    std::string declaration = "extern \"C\" " + (returned ? dpiType(graph_.valueLogicalType(results[0])) : "void") + " " + symbol + "(";
    std::string call = "::" + symbol + "(";
    std::size_t input = 2, inoutInput = 2 + std::count(directions.begin(), directions.end(), "input");
    std::size_t output = returned, inoutOutput = returned + std::count(directions.begin(), directions.end(), "output");
    std::vector<Code> body;
    countOperation(body, op, "effect");
    std::vector<std::pair<ValueId, std::string>> produced;
    for (std::size_t i = 0; i < directions.size(); ++i) {
        if (i) { declaration += ","; call += ","; }
        LogicalType target{*::wolvrix::lib::dialect::grhsim::parseDpiValueType(kinds[i]), int32_t(widths[i]), signs[i], core::LogicDomain::TwoState, {}};
        const auto base = dpiType(target);
        if (directions[i] == "input") {
            declaration += target.kind == core::ValueType::String ? "const char*" : target.width > 64 && target.kind == core::ValueType::Logic ? "const " + base + "&" : base;
            const auto source = args[input++];
            if (target.kind == core::ValueType::String) call += "(" + readSource(source) + ").c_str()";
            else {
                const auto argument = temporary(base, "dpi_argument");
                body.push_back(Code::line(argument + " = " + convert(readSource(source), graph_.valueLogicalType(source), target) + ";"));
                call += argument;
            }
        } else {
            declaration += base + "*";
            const auto argument = temporary(base, "dpi_argument");
            const auto initial = directions[i] == "inout" ? convert(readSource(args[inoutInput]), graph_.valueLogicalType(args[inoutInput]), target) :
                target.kind == core::ValueType::String ? "std::string{}" : "0";
            body.push_back(Code::line(argument + " = " + initial + ";"));
            if (directions[i] == "inout") ++inoutInput;
            produced.emplace_back(results[directions[i] == "output" ? output++ : inoutOutput++], argument);
            call += "&" + argument;
        }
    }
    declaration += ");\n"; call += ")";
    if (dpiDeclarations_.find(declaration) == std::string::npos) dpiDeclarations_ += declaration;
    if (returned) {
        const auto result = temporary(dpiType(graph_.valueLogicalType(results[0])), "dpi_return", results[0]);
        body.push_back(Code::line(result + " = " + call + ";")); produced.insert(produced.begin(), {results[0], result});
    } else body.push_back(Code::line(call + ";"));
    for (const auto& [result, source] : produced) {
        const auto normalized = temporary(cppType(graph_.valueLogicalType(result)), "normalized_return", result);
        body.push_back(Code::line(normalized + " = " + clean(source, graph_.valueLogicalType(result)) + ";"));
        publish(body, result, normalized);
    }
    code.push_back(Code::block("if (" + fireExpression(args[0]) + " && " + readSource(args[1]) + ")", std::move(body)));
}

void CpuStEmitContext::task(std::vector<Code>& code, OperationId op,
                           std::span<const OperationId> guardedArguments) {
    const auto name = attr(op, "name");
    static const std::set<std::string> supported{"display", "write", "strobe", "monitor", "fdisplay", "fwrite", "info", "warning", "error", "fatal", "finish", "stop"};
    if (!supported.contains(name) || attr(op, "procKind") == "final")
        throw std::invalid_argument("CPU system task is not implemented: " + name);
    const auto args = graph_.opOperands(op);
    std::string condition = fireExpression(args[0]) + " && " + readSource(args[1]);
    const bool once = attr(op, "procKind") == "initial";
    if (once) condition += " && !" + fieldRef(kSystemState, this->name(op));
    std::vector<Code> body;
    countOperation(body, op, "effect");
    if (name == "monitor") {
        body.push_back(Code::line(fieldRef(kSystemState, "active_monitor_site") + " = " + outputTaskAddress(op) + ";"));
        body.push_back(Code::line(fieldRef(kSystemState, "monitor_report_pending") + " = true;"));
    } else if (name == "strobe") {
        body.push_back(Code::line(fieldRef(kSystemState, "pending_strobe_calls") + ".push_back(" + outputTaskAddress(op) + ");"));
    } else {
        for (const auto producer : guardedArguments) operation(body, producer);
        emitTaskCall(body, op);
    }
    if (once) body.push_back(Code::line(fieldRef(kSystemState, this->name(op)) + " = true;"));
    code.push_back(Code::block("if (" + condition + ")", std::move(body)));
}

void CpuStEmitContext::emitTaskCall(std::vector<Code>& code, OperationId op) {
    const auto args = graph_.opOperands(op);
    std::string call = "system_task(" + quote(attr(op, "name")) + ", {";
    const auto literalFormat = core::readAttribute<std::string>(graph_, op, dialect::grhsim::kLiteralFormat);
    if (literalFormat) {
        const auto nul = literalFormat->find('\0');
        const auto length = nul == std::string::npos ? literalFormat->size() : nul;
        call += "TaskArg{'f', " + quote(*literalFormat) + ", " + std::to_string(length) + ", 0, false}";
    }
    for (std::size_t i = 2; i < args.size(); ++i) {
        if (i != 2 || literalFormat) call += ",";
        const auto type = scalarType(graph_.valueLogicalType(args[i]));
        const auto source = packed(args[i], code, true);
        call += "TaskArg{'" + std::string(type.kind == core::ValueType::Logic ? "l" : type.kind == core::ValueType::Real ? "r" : "s") +
            "', &" + source + ", sizeof(" + source + "), " + std::to_string(type.width) + ", " + (type.isSigned ? "true" : "false") + "}";
    }
    code.push_back(Code::line(call + "});"));
}

Function CpuStEmitContext::buildSuperNode(std::size_t ordinal, std::string functionName, std::string activationFlags,
                                         std::size_t activationBytes) {
    const auto& key = computeOwners_[ordinal];
    Function function{std::move(functionName)};
    function.budgetByStatements = compactSupernodeExpressions_;
    computeActivationFlags_ = std::move(activationFlags);
    computeActivationBytes_ = activationBytes;
    usesComputeActivationFlags_ = false;
    inFunction(function, key, [&](auto& code) {
        const auto time = local("std::uint64_t", "start");
        code.push_back(Code::block("if constexpr (WOLVRIX_GRHSIM_SN_TIMING)", {
            Code::line(time + " = profileEnabled_ ? profile_clock() : 0;")
        }));
        const auto ops = topological(members_.at(key));
        bool nonthrowingPrefix = true;
        for (const auto op : ops) {
            if (nonthrowingPrefix) for (const auto value : graph_.opResults(op)) {
                if (constantSources_.contains(value)) publishedConstants_.insert(value);
            }
            const auto effect = core::operationEffect(graph_, op);
            if ((effect != core::OpEffect::Pure && effect != core::OpEffect::ReadState) ||
                graph_.opKind(op) == dialect::grhsim::op::systemFunction)
                nonthrowingPrefix = false;
            for (const auto value : graph_.opOperands(op))
                if (graph_.valueLogicalType(value).kind != core::ValueType::Logic) nonthrowingPrefix = false;
            for (const auto value : graph_.opResults(op))
                if (graph_.valueLogicalType(value).kind != core::ValueType::Logic) nonthrowingPrefix = false;
        }
        function.localizePrivateNumericSpills = nonthrowingPrefix;
        beginPublications(code, ops);
        if (singleClock_) for (const auto state : sharedNextStates_[ordinal])
            if (!scalarNextSlots_.contains(state) || resetWakeOwners_.contains(state))
                code.push_back(Code::line(nextStateWritten(state) + " = false;"));
        emitComputeOperations(code, ops, planGuardedWrite(ops));
        if (singleClock_) for (const auto state : sharedNextStates_[ordinal]) {
            // CUR still contains the value that NEXT held at entry. Using it
            // here lets overlapping writes cancel without a separate snapshot.
            const auto reset = resetWakeOwners_.find(state);
            const bool wakeReset = reset != resetWakeOwners_.end() && ordinal < reset->second;
            if (scalarNextSlots_.contains(state)) {
                if (wakeReset) {
                    const auto changed = temporary("bool", "wake_reset");
                    code.push_back(Code::line(changed + " = " + nextStateWritten(state) + " & (" +
                                              scalarNextChanged(state) + " != 0);"));
                    activate(code, {reset->second}, ordinal, changed);
                }
                continue;
            }
            std::vector<Code> publish;
            enqueueNextCopy(publish, state);
            if (wakeReset) activate(publish, {reset->second}, ordinal);
            code.push_back(Code::block("if (" + nextStateWritten(state) + " && " +
                nextStateRef(state) + " != " + stateRef(state) + ")", std::move(publish)));
        }
        finishPublications(code);
        markOwnerShadows(code, ordinal);
        code.push_back(Code::block("if constexpr (WOLVRIX_GRHSIM_SN_TIMING)", {
            Code::block("if (profileEnabled_)", {
                Code::line("snTimeTicks_[" + std::to_string(ordinal) + "] += profile_clock() - " + time + ";"),
                Code::line("++snTimeFires_[" + std::to_string(ordinal) + "];")
            })
        }));
        code.push_back(Code::line("GRHSIM_PERF_COUNT(computeBatchExecCount);"));
    });
    computeActivationFlags_.clear();
    if (!inlineSupernodes_ && usesComputeActivationFlags_) {
        const auto type = "std::uint" + std::to_string(activationBytes * 8) + "_t*";
        function.parameters = type + " compute_active_flags";
        function.locals.push_back({type, "compute_active_flags", "{}", true});
    }
    return function;
}

void CpuStEmitContext::buildPhases() {
    phase("build-phases-start");
    Function input{"p_input"};
    inFunction(input, {}, [&](auto& code) {
        if (hasStrobe_)
            code.push_back(Code::line(fieldRef(kSystemState, "pending_strobe_calls") + ".clear();"));
        std::set<std::size_t> sampledOwners;
        for (const auto op : sampledFunctions_) {
            code.push_back(Code::line(fieldRef(kSystemState, name(op)) + " = false;"));
            sampledOwners.insert(ordinal_.at(executionOwner(op)));
        }
        sampledOwners.insert(risingOwners_.begin(), risingOwners_.end());
        activate(code, sampledOwners);
        for (const auto& port : inputs_) {
            const auto type = graph_.valueLogicalType(port.value);
            const auto inputValue = "this->" + identifier(port.name);
            const auto snapshot = read(port.value);
            std::vector<Code> changed;
            std::string condition;
            if (type.shape.empty()) {
                const auto incoming = temporary(cppType(type), "input_sample", port.value);
                code.push_back(Code::line(incoming + " = " + clean(inputValue, type) + ";"));
                condition = snapshot + " != " + incoming;
                changed.push_back(Code::line(snapshot + " = " + incoming + ";"));
            } else {
                const auto leaf = leafType(type);
                const auto incoming = temporary(cppType(leaf), "input_leaf", port.value);
                condition = temporary("bool", "input_changed", port.value);
                const auto i = temporary("std::size_t", "leaf_index");
                const auto slot = row(snapshot, type.shape, i);
                code.push_back(Code::line(condition + " = false;"));
                code.push_back(Code::block("for (" + i + " = 0; " + i + " < " + std::to_string(type.width / leaf.width) + "; ++" + i + ")", {
                    Code::line(incoming + " = " + clean(row(inputValue, type.shape, i), leaf) + ";"),
                    Code::line(condition + " |= " + slot + " != " + incoming + ";"),
                    Code::line(slot + " = " + incoming + ";")
                }));
            }
            if (branchlessPublications_ && !monitorSubscribers_.contains(port.value)) {
                if (type.shape.empty()) {
                    const auto dirty = temporary("bool", "input_changed", port.value);
                    code.push_back(Code::line(dirty + " = " + condition + ";"));
                    condition = dirty;
                    code.insert(code.end(), std::make_move_iterator(changed.begin()), std::make_move_iterator(changed.end()));
                }
                publishActivations(code, port.value, condition);
            } else {
                publishWriterEnables(changed, port.value, snapshot);
                notifyMonitors(changed, port.value);
                publishActivations(changed, port.value);
                if (!changed.empty()) code.push_back(Code::block("if (" + condition + ")", std::move(changed)));
            }
        }
    }); addFunction(std::move(input));
    phase("phase-input");

    if (!singleClock_) {
        Function event{"p_event"};
        inFunction(event, {"event"}, [&](auto& code) {
            if (members_.contains({"event"})) for (const auto op : topological(members_.at({"event"}))) operation(code, op);
        });
        addFunction(std::move(event));
        phase("phase-event");
    }

    Function compute{"p_compute"};
    if (singleClock_) {
        compute.body.push_back(Code::line("pending_next_copy_count_ = 0;"));
        compute.body.push_back(Code::line("next_active_bits.fill(0);"));
    }
    compute.body.push_back(Code::line("if constexpr (WOLVRIX_GRHSIM_SN_TIMING) if (computeActivityEnabled_) computeActivityBins_.fill(0);"));
    std::size_t batch = 0;
    Function active{"compute_active_batch_0"};
    active.localizePrivateNumericSpills = true;
    active.splitByLineBudget = !inlineComputeSegmentBytes_;
    std::set<std::string> activeLocals;
    std::vector<Code> wordGroup;
    std::size_t batchLines = 3;
    std::size_t batchBytes = 0;
    std::size_t batchBegin = 0;
    std::size_t batchFunctionBegin = functionNames_.size();
    std::size_t inlinedLines = 0;
    // Leave room in a normal batch for pending-byte guards and dispatch.
    constexpr std::size_t dispatchLines = 768;
    const auto inlineBudget = maxLines_ > dispatchLines ? std::min(maxLines_ - dispatchLines, std::size_t{256}) : 0;
    constexpr std::size_t wordsPerGroup = 8;
    constexpr std::size_t activeBatchWords = 24;
    static_assert(activeBatchWords % wordsPerGroup == 0);
    const auto pendingByte = [](std::size_t word) {
        return "compute_partition_pending_bits[" + std::to_string(word) + "]";
    };
    const auto appendGuardedPendingByte = [&](std::size_t word, Code guardedByte) {
        wordGroup.push_back(std::move(guardedByte));
        if (wordGroup.size() == wordsPerGroup) {
            const auto first = word + 1 - wordsPerGroup;
            active.body.push_back(Code::block("if (compute_pending_word(" + std::to_string(first) + "))",
                                              std::move(wordGroup)));
            wordGroup.clear();
            guardedInlineComputeWordCount_ += guardInlineComputeWords_;
        }
    };
    const auto finishBatch = [&](std::size_t end) {
        // A wide guard only covers bytes in its segment.
        active.body.insert(active.body.end(), std::make_move_iterator(wordGroup.begin()),
                           std::make_move_iterator(wordGroup.end()));
        wordGroup.clear();
        if (active.body.empty()) return;
        auto call = Code::line(active.name + "();");
        if (inlineComputeSegmentBytes_) {
            compute.body.push_back(std::move(call));
        } else if (inlineSupernodes_) {
            std::string pending;
            for (auto word = batchBegin; word < end; ++word) {
                if (!pending.empty()) pending += " | ";
                pending += pendingByte(word);
            }
            compute.body.push_back(Code::block("if (" + pending + ")", {std::move(call)}));
        } else if (compactComputeDispatch_ || (guardComputeBatches_ && end - batchBegin == activeBatchWords)) {
            std::string pending;
            auto first = batchBegin;
            for (; first + wordsPerGroup <= end; first += wordsPerGroup) {
                if (!pending.empty()) pending += " | ";
                pending += "compute_pending_word(" + std::to_string(first) + ")";
            }
            for (; first < end; ++first) {
                if (!pending.empty()) pending += " | ";
                pending += pendingByte(first);
            }
            compute.body.push_back(Code::block("if (" + pending + ")", {std::move(call)}));
            ++guardedComputeBatchCount_;
        } else {
            compute.body.push_back(std::move(call));
        }
        addFunction(std::move(active));
        if (compactComputeDispatch_)
            computeBatchFunctionEnds_.emplace(batchFunctionBegin, functionNames_.size());
        batchFunctionBegin = functionNames_.size();
        inlinedLines = 0;
        active = Function{"compute_active_batch_" + std::to_string(++batch)};
        active.localizePrivateNumericSpills = true;
        active.splitByLineBudget = !inlineComputeSegmentBytes_;
        activeLocals.clear();
        batchLines = 3;
        batchBytes = 0;
        batchBegin = end;
    };
    const auto wordCount = (computeOwners_.size() + 7) / 8;
    const auto sparseComputeBytes = selectIndices(options_, "sparse-compute-bytes", wordCount, true);
    const auto safeLocalFlags = [&](std::size_t begin, std::size_t end) {
        for (auto ordinal = begin; ordinal < end; ++ordinal) {
            if (std::ranges::any_of(members_.at(computeOwners_[ordinal]),
                                    [&](OperationId op) { return mayInterruptCompute(op); }))
                return false;
        }
        return true;
    };
    for (std::size_t word = 0; word < wordCount;) {
        const auto begin = word * 8;
        // Leave room for the complete loop, the switch, and its locals. The
        // function writer can split batches between complete dispatch groups.
        constexpr std::size_t wideBits = wordsPerGroup * 8;
        constexpr std::size_t wideDispatchLines = 22 + 4 * wideBits;
        const bool sparseWord = sparseComputeWords_ && word % wordsPerGroup == 0 &&
            begin + wideBits <= computeOwners_.size() && wideDispatchLines <= maxLines_ &&
            safeLocalFlags(begin, begin + wideBits);
        const std::size_t pendingBytes = sparseWord ? wordsPerGroup : 1;
        const auto end = std::min(begin + pendingBytes * 8, computeOwners_.size());
        if (timing_.enabled() && begin % 4096 == 0) {
            timing_.mark("compute-progress", {{"ordinal", begin}, {"total", computeOwners_.size()}});
            phase("compute-function-totals");
        }
        // If a callback can reenter or throw, leave the unvisited bits in
        // the model. String operations can also unwind while allocating.
        const bool useLocalFlags = sparseWord || safeLocalFlags(begin, end);
        const auto pending = pendingByte(word);
        const auto flagsName = "compute_active_flags_" + std::to_string(word);
        const auto flags = "@" + flagsName + "@";
        const auto& dispatchBits = useLocalFlags ? flags : pending;
        // A switch and its loop must stay in the same generated function.
        const auto sparseLines = 14 + 4 * (end - begin) + (end - begin == 8 ? 1 : 0);
        const bool sparse = !sparseWord && !inlineSupernodes_ && useLocalFlags && end - begin > 1 &&
            !sparseComputeBytes.empty() && sparseComputeBytes[word] && sparseLines <= maxLines_;
        std::vector<Code> wordBody;
        std::vector<Code> cases;
        if (!sparseWord) {
            wordBody.push_back(Code::line("if constexpr (WOLVRIX_GRHSIM_SN_TIMING) if (computeActivityEnabled_) record_compute_byte(" +
                                          pending + ");"));
        }
        if (!sparseWord && useLocalFlags) {
            wordBody.push_back(Code::line(flags + " = std::exchange(" + pending + ", 0);"));
        }
        const auto counterBegin = counterSites_.size();
        std::vector<Local> wordLocals;
        if (useLocalFlags) wordLocals.push_back({sparseWord ? "std::uint64_t" : "std::uint8_t", flagsName});
        std::size_t wideInlinedLines = 0;
        bool localizeSpills = true;
        for (auto ordinal = begin; ordinal < end; ++ordinal) {
            const auto bit = std::to_string(std::uint32_t{1} << (ordinal % 8));
            const auto activateFlags = useLocalFlags ? (inlineSupernodes_ ? flags : "(*@compute_active_flags@)") : "";
            auto node = buildSuperNode(ordinal, inlineSupernodes_ ? active.name : "sn_" + std::to_string(ordinal),
                                       activateFlags, pendingBytes);
            std::vector<Code> body;
            if (!useLocalFlags)
                body.push_back(Code::line(pending + " &= static_cast<std::uint8_t>(~UINT8_C(" + bit + "));"));
            std::size_t nodeLines = 0;
            if (compactComputeDispatch_ && useLocalFlags && !sparse &&
                counterSnapshot_.empty() && node.localizePrivateNumericSpills &&
                inlinedLines + 1 < inlineBudget && node.body.size() + node.locals.size() <= computeInlineMaxLines_ &&
                std::ranges::none_of(node.locals, [&](const auto& local) {
                    return !local.parameter && (local.type.starts_with("std::array<") ||
                        local.type.find("_BitInt") != std::string::npos || activeLocals.contains(local.name));
                })) {
                nodeLines = std::accumulate(node.body.begin(), node.body.end(), node.locals.size(),
                    [](std::size_t lines, const Code& statement) { return lines + statement.lines(); });
            }
            if (nodeLines && nodeLines <= computeInlineMaxLines_ && inlinedLines + nodeLines <= inlineBudget &&
                (!sparseWord || wideDispatchLines + wideInlinedLines + nodeLines <= maxLines_)) {
                // The activation pointer's only use is an OR into the
                // dispatcher's current pending mask.
                constexpr std::string_view parameter = "(*@compute_active_flags@)";
                const auto rebind = [&](auto&& self, Code& statement) -> void {
                    if (const auto pos = statement.text.find(parameter); pos != std::string::npos)
                        statement.text.replace(pos, parameter.size(), flags);
                    for (auto& child : statement.body) self(self, child);
                    for (auto& child : statement.alternative) self(self, child);
                };
                for (auto& statement : node.body) rebind(rebind, statement);
                for (auto& member : node.locals) {
                    if (!member.parameter) {
                        activeLocals.insert(member.name);
                        active.locals.push_back(std::move(member));
                    }
                }
                body.insert(body.end(), std::make_move_iterator(node.body.begin()), std::make_move_iterator(node.body.end()));
                computeFunctionNames_.push_back(active.name);
                inlinedLines += nodeLines;
                wideInlinedLines += nodeLines;
                ++inlinedTinyComputeNodes_;
            } else if (inlineSupernodes_) {
                localizeSpills &= node.localizePrivateNumericSpills;
                wordLocals.insert(wordLocals.end(), std::make_move_iterator(node.locals.begin()),
                                  std::make_move_iterator(node.locals.end()));
                body.insert(body.end(), std::make_move_iterator(node.body.begin()), std::make_move_iterator(node.body.end()));
            } else {
                body.push_back(Code::line(node.name + (node.parameters.empty() ? "();" : "(&" + flags + ");")));
                computeFunctionNames_.push_back(node.name);
                addFunction(std::move(node));
            }
            if (sparse || sparseWord) {
                body.push_back(Code::line("break;"));
                cases.push_back(Code::block("case " + std::to_string(ordinal - begin) + ":", std::move(body)));
            } else {
                wordBody.push_back(Code::block("if (" + dispatchBits + " & UINT8_C(" + bit + "))", std::move(body)));
            }
        }
        if (sparseWord) {
            // A supernode may add only later bits. Reading the local word on
            // each iteration discovers them without revisiting earlier owners.
            cases.push_back(Code::line("default: __builtin_unreachable();"));
            std::vector<Code> dispatch{
                Code::line("const auto bit = std::countr_zero(" + flags + ");"),
                Code::line("if constexpr (WOLVRIX_GRHSIM_SN_TIMING) if (computeActivityEnabled_) record_compute_word_byte(" + flags + ", bit, previous_byte);"),
                Code::line(flags + " &= " + flags + " - 1;"),
                Code::block("switch (bit)", std::move(cases))
            };
            active.locals.push_back(std::move(wordLocals.front()));
            active.body.push_back(Code::line(flags + " = take_compute_pending_word(" + std::to_string(word) + ");"));
            active.body.push_back(Code::block("if (" + flags + ")", {
                Code::line("[[maybe_unused]] unsigned previous_byte = 8;"),
                Code::doWhile(std::move(dispatch), flags)
            }));
            ++sparseComputeWordCount_;
            word += pendingBytes;
            if (word % activeBatchWords == 0) finishBatch(word);
            continue;
        }
        if (sparse) {
            // Every bit in a full byte names a valid ordinal. Clang can omit
            // the switch bounds check when it cannot infer the range of ctz.
            if (end - begin == 8) cases.push_back(Code::line("default: __builtin_unreachable();"));
            wordBody.push_back(Code::doWhile({
                Code::line("const auto bit = std::countr_zero(" + flags + ");"),
                Code::line(flags + " &= " + flags + " - 1;"),
                Code::block("switch (bit)", std::move(cases))
            }, flags));
            ++sparseComputeByteCount_;
        }
        auto guarded = Code::block("if (" + pending + ")", std::move(wordBody));
        if (inlineSupernodes_) {
            // Split between pending bytes so a byte's local flags and all of
            // its forward activations remain in the same function.
            if (inlineComputeSegmentBytes_) {
                if (batchBytes >= inlineComputeSegmentBytes_) finishBatch(word);
                const auto sourceBytes = [](auto&& self, const Code& statement, std::size_t indent) -> std::size_t {
                    auto bytes = indent + statement.text.size() + 1;
                    if (!statement.comment.empty()) bytes += statement.comment.size() + 7;
                    if (!statement.scope) return bytes;
                    bytes += indent + statement.suffix.size() + 4;
                    for (const auto& child : statement.body) bytes += self(self, child, indent + 4);
                    if (!statement.alternative.empty()) bytes += indent + 9;
                    for (const auto& child : statement.alternative) bytes += self(self, child, indent + 4);
                    return bytes;
                };
                batchBytes += sourceBytes(sourceBytes, guarded, 4);
                for (const auto& local : wordLocals) {
                    batchBytes += local.type.size() + local.name.size() + local.initializer.size() + 7;
                    if (!local.comment.empty()) batchBytes += local.comment.size() + 7;
                }
            } else {
                const auto lines = guarded.lines() + wordLocals.size();
                if (batchLines + lines > maxLines_ && !active.body.empty()) finishBatch(word);
                batchLines += lines;
            }
            active.localizePrivateNumericSpills &= localizeSpills;
            for (auto& member : wordLocals)
                if (activeLocals.insert(member.name).second) active.locals.push_back(std::move(member));
            computeFunctionNames_.insert(computeFunctionNames_.end(), end - begin, active.name);
            for (std::size_t site = counterBegin; site < counterSites_.size(); ++site)
                counterSites_[site].function = active.name;
            if (guardInlineComputeWords_) appendGuardedPendingByte(word, std::move(guarded));
            else active.body.push_back(std::move(guarded));
        } else {
            active.locals.insert(active.locals.end(), std::make_move_iterator(wordLocals.begin()),
                                 std::make_move_iterator(wordLocals.end()));
            appendGuardedPendingByte(word, std::move(guarded));
        }
        ++word;
        if (!inlineComputeSegmentBytes_ && word % activeBatchWords == 0) finishBatch(word);
    }
    finishBatch(wordCount);
    compute.body.push_back(Code::line("if constexpr (WOLVRIX_GRHSIM_SN_TIMING) if (computeActivityEnabled_) computeActivitySteps_.push_back(computeActivityBins_);"));
    phase("phase-active-dispatch");
    addFunction(std::move(compute));
    if (singleClock_) buildNextCommit();
    else {
        buildCommitStateSamples();
        buildCommit();
    }
    buildOutput();
    if (!startupResetWrites_.empty()) buildStartupReset();

    Function eval{singleClock_ ? "step" : "eval"};
    inFunction(eval, {}, [&](auto& code) {
        if (!counterSnapshot_.empty()) code.push_back(Code::line("++opExecEvals_;"));
        code.push_back(Code::line("GRHSIM_PERF_COUNT(evalCount);"));
        if (singleClock_) {
            code.push_back(Code::line("p_input();"));
            if (!startupResetWrites_.empty()) {
                code.push_back(Code::block("if (first_step_)", {
                    Code::line("first_step_ = false;"), Code::line("sample_startup_reset();")
                }));
            }
            code.push_back(Code::line("const bool resume_compute = compute_interrupted_;"));
            code.push_back(Code::line("compute_interrupted_ = true;"));
            code.push_back(Code::line("p_compute();"));
            if (inPlaceNextArrays_.size() != nextStates_.size())
                code.push_back(Code::line("if (resume_compute) recover_next_copies();"));
            code.push_back(Code::line("p_commit();"));
            code.push_back(Code::line("compute_interrupted_ = false;"));
            code.push_back(Code::line("GRHSIM_PERF_COUNT(totalRoundCount);"));
            code.push_back(Code::line("GRHSIM_PERF_COUNT(round1Count);"));
            code.push_back(Code::line("p_output();"));
            if (waveform_) code.push_back(Code::line("dump_waveform();"));
            return;
        }
        code.push_back(Code::line("p_input();"));
        const auto round = local("std::size_t", "round");
        code.push_back(Code::doWhile({
            Code::line("if (++" + round + " > " + std::to_string(maxRounds_) + ") throw std::runtime_error(\"grhsim fixed-point round limit exceeded\");"),
            Code::line("p_event();"),
            Code::line("p_compute();"),
            Code::line("GRHSIM_PERF_COUNT(totalRoundCount);")
        }, "p_commit()"));
        code.push_back(Code::line("if (" + round + " == 1) GRHSIM_PERF_COUNT(round1Count);"));
        code.push_back(Code::line("if (" + round + " == 2) GRHSIM_PERF_COUNT(round2Count);"));
        code.push_back(Code::line("p_output();"));
        if (waveform_) code.push_back(Code::line("dump_waveform();"));
    }); addFunction(std::move(eval), true);
    phase("build-phases-done");
}

void CpuStEmitContext::buildStartupReset() {
    Function startup{"sample_startup_reset"};
    inFunction(startup, {}, [&](auto& code) {
        std::vector<Code> writes;
        for (const auto& [state, data] : startupResetWrites_) {
            const auto type = dialect::grh::stateLogicalType(graph_, state);
            const auto value = bits(attr(graph_.valueDef(data), "constValue"), type.width, type.isSigned);
            writes.push_back(Code::line(stateRef(state) + " = " + literal(value, type) + ";"));
            writes.push_back(Code::line(nextStateRef(state) + " = " + stateRef(state) + ";"));
        }
        // Keep the reset condition attached when the emitter splits a large function.
        code.push_back(Code::block("if (" + read(startupResetPort_) + ")", std::move(writes)));
    });
    addFunction(std::move(startup));
}

void CpuStEmitContext::emitScalarNextCommit(std::vector<Code>& code, const std::vector<OperationId>& states) {
    const auto activeBytes = (computeOwners_.size() + 7) / 8;
    const auto dirty = scalarNextDirty(scalarNextSlots_.at(states.front()).group);
    std::map<std::size_t, std::map<std::uint8_t, std::uint64_t>> words;
    unsigned scalarLanes = 0;
    for (const auto state : states) {
        const auto lane = scalarNextSlots_.at(state).mask;
        const auto current = stateRef(state);
        const auto next = nextStateRef(state);
        if (smallNextArrays_.contains(state) || bitmapNextArrays_.contains(state)) {
            std::vector<Code> write;
            if (smallNextArrays_.contains(state)) {
                write.push_back(Code::line(current + " = " + next + ";"));
            } else {
                write.push_back(Code::line(nextArrayRows(state) + ".commit(" + current + ", " + next + ");"));
            }
            activate(write, stateFanout_[state], {}, {}, "next_active_bits");
            auto condition = "(" + dirty + " & UINT8_C(" + std::to_string(lane) + "))";
            if (smallNextArrays_.contains(state)) condition += " && " + current + " != " + next;
            code.push_back(Code::block("if (" + condition + ")", std::move(write)));
            continue;
        }
        scalarLanes |= lane;
        for (const auto reader : stateFanout_[state]) {
            const auto word = reader / 64;
            words[word][lane] |= std::uint64_t{1} << (reader % 64);
        }
        code.push_back(Code::line(current + " = " + next + ";"));
    }
    const auto allLanes = (1u << states.size()) - 1;
    if (scalarLanes) {
        const auto touched = scalarLanes == allLanes ? dirty :
            "static_cast<std::uint8_t>(" + dirty + " & UINT8_C(" + std::to_string(scalarLanes) + "))";
        code.push_back(Code::line("if constexpr (WOLVRIX_GRHSIM_PERF) perf_.touchedScalarStateCount += std::popcount(" +
                                  touched + ");"));
    }
    for (const auto& [word, laneMasks] : words) {
        const auto firstByte = word * 8;
        std::uint64_t combined = 0;
        for (const auto& [lane, mask] : laneMasks) combined |= mask;
        while (combined) {
            const auto byteOffset = static_cast<std::size_t>(std::countr_zero(combined) / 8);
            const auto bytes = static_cast<std::size_t>((std::bit_width(combined) + 7) / 8) - byteOffset;
            const auto needed = std::bit_ceil(bytes);
            const auto available = std::min(activeBytes - firstByte, std::size_t{8}) - byteOffset;
            const auto wordBytes = needed <= available ? needed : std::bit_floor(available);
            const auto shift = byteOffset * 8;
            const auto wordMask = (~std::uint64_t{0} >> (64 - wordBytes * 8)) << shift;
            std::map<std::uint64_t, unsigned> lanesByMask;
            for (const auto& [lane, mask] : laneMasks) {
                const auto bits = (mask & wordMask) >> shift;
                if (bits) lanesByMask[bits] |= lane;
            }
            std::string masks;
            for (const auto& [bits, lanes] : lanesByMask) {
                if (!masks.empty()) masks += " | ";
                const auto mask = "UINT64_C(" + std::to_string(bits) + ")";
                if (lanes == allLanes) masks += mask;
                else masks += "(static_cast<std::uint64_t>(-((" + dirty + " & UINT8_C(" + std::to_string(lanes) +
                              ")) != 0)) & " + mask + ")";
            }
            const auto type = "std::uint" + std::to_string(wordBytes * 8) + "_t";
            code.push_back(Code::line("activate_next_word(" + std::to_string(firstByte + byteOffset) + ", static_cast<" +
                type + ">(" + masks + "));"));
            combined &= ~wordMask;
        }
    }
    code.push_back(Code::line(dirty + " = 0;"));
}

void CpuStEmitContext::buildScalarNextCommit(std::vector<Code>& code) {
    // A block-wide load rejects eight clean groups at once.
    constexpr std::size_t groupsPerBlock = 8;
    for (std::size_t begin = 0; begin < scalarNextGroups_.size(); begin += groupsPerBlock) {
        const auto end = std::min(begin + groupsPerBlock, scalarNextGroups_.size());
        std::vector<Code> actions;
        for (auto group = begin; group < end; ++group) {
            std::vector<Code> copy;
            emitScalarNextCommit(copy, scalarNextGroups_[group]);
            actions.push_back(Code::block("if (" + scalarNextDirty(group) + ")", std::move(copy)));
        }
        if (end - begin == groupsPerBlock) {
            code.push_back(Code::block("if (scalar_next_word_pending(" + std::to_string(begin) + "))",
                                      std::move(actions)));
        } else {
            code.insert(code.end(), std::make_move_iterator(actions.begin()), std::make_move_iterator(actions.end()));
        }
    }
}

void CpuStEmitContext::buildNextCommit() {
    Function commit{"p_commit"};
    for (std::size_t slot = 0; slot < nextStates_.size(); ++slot) {
        const auto state = nextStates_[slot];
        if (scalarNextSlots_.contains(state) || inPlaceNextArrays_.contains(state)) continue;
        Function copyNext{"copy_next_" + std::to_string(slot)};
        if (rowNextStates_.contains(state)) {
            const auto pending = nextArrayRows(state);
            copyNext.body.push_back(Code::line(pending + ".commit(" + stateRef(state) + ", " + nextStateRef(state) + ");"));
            activate(copyNext.body, stateFanout_[state], {}, {}, "next_active_bits");
        } else {
            if (splitNextStates_.contains(state)) {
                // Ordinary writes and the reset group can both queue this state.
                // Only the final staged value should publish and activate readers.
                copyNext.body.push_back(Code::line("if (" + nextStateRef(state) + " == " + stateRef(state) + ") return;"));
            }
            if (splitNextStates_.contains(state) || !inPlaceNextArrays_.empty()) {
                // With direct array writes, Compute's bitmap must contain
                // only direct activations until recovery has rebuilt the agenda.
                activate(copyNext.body, stateFanout_[state], {}, {}, "next_active_bits");
            }
            copyNext.body.push_back(Code::line(stateRef(state) + " = " + nextStateRef(state) + ";"));
            if (dialect::grh::stateLogicalType(graph_, state).shape.empty())
                copyNext.body.push_back(Code::line("GRHSIM_PERF_COUNT(touchedScalarStateCount);"));
        }
        addFunction(std::move(copyNext));
    }
    commit.body.push_back(Code::block("for (std::size_t i = 0; i < pending_next_copy_count_; ++i)", {
        Code::line("(this->*pending_next_copies_[i])();")
    }));
    commit.body.push_back(Code::line("pending_next_copy_count_ = 0;"));
    buildScalarNextCommit(commit.body);
    commit.body.push_back(Code::line("compute_partition_pending_bits = next_active_bits;"));
    addFunction(std::move(commit));

    if (inPlaceNextArrays_.size() == nextStates_.size()) return;
    // A throwing callback can leave staged writes in an already consumed owner.
    // Rebuild the agenda after a resumed Compute using the final staged values.
    Function recover{"recover_next_copies"};
    recover.body.push_back(Code::line("pending_next_copy_count_ = 0;"));
    // Compute cleared the bitmap when it resumed. Keep the direct writes'
    // wakes from its uninterrupted tail as we rebuild the staged-write agenda.
    if (inPlaceNextArrays_.empty()) recover.body.push_back(Code::line("next_active_bits.fill(0);"));
    for (const auto state : nextStates_) {
        // Group flags are kept until Commit, including across interruptions.
        if (scalarNextSlots_.contains(state) || inPlaceNextArrays_.contains(state)) continue;
        std::vector<Code> publish;
        enqueueNextCopy(publish, state);
        const auto pending = rowNextStates_.contains(state) ? nextArrayRows(state) + ".pending()" :
            nextStateRef(state) + " != " + stateRef(state);
        recover.body.push_back(Code::block("if (" + pending + ")", std::move(publish)));
    }
    addFunction(std::move(recover));
}

void CpuStEmitContext::buildCommitStateSamples() {
    if (commitStateSamples_.empty()) return;
    std::vector<OperationId> sampledStates(commitStateSamples_.size());
    for (const auto& [state, sample] : commitStateSamples_) sampledStates[sample.slot] = state;
    Function function{"sample_commit_states"};
    inFunction(function, {"commit"}, [&](auto& code) {
        for (std::size_t begin = 0; begin < sampledStates.size(); begin += 64) {
            const auto word = "commit_state_sample_dirty_bits[" + std::to_string(begin / 64) + "]";
            std::vector<Code> refresh;
            const auto end = std::min(begin + 64, sampledStates.size());
            for (std::size_t slot = begin; slot < end; ++slot) {
                const auto state = sampledStates[slot];
                std::vector<Code> publishSample;
                for (const auto value : commitStateSamples_.at(state).values)
                    publish(publishSample, value, stateRef(state));
                const auto bit = std::uint64_t{1} << (slot % 64);
                refresh.push_back(Code::block("if (" + word + " & UINT64_C(" + std::to_string(bit) + "))",
                                              std::move(publishSample)));
            }
            refresh.push_back(Code::line(word + " = 0;"));
            code.push_back(Code::block("if (" + word + ")", std::move(refresh)));
        }
    });
    addFunction(std::move(function));
}

void CpuStEmitContext::buildCommitShadow(std::vector<Code>& code, const sim::CommitBlock& block,
                                         std::size_t index, std::size_t slot, bool testEnable) {
    code.push_back(Code::line("GRHSIM_PERF_COUNT(commitShadowExecCount);"));
    if (!testEnable) {
        for (const auto op : block.shadows[index].writers) writer(code, op, false, slot);
        return;
    }
    // Writers grouped by their shared enable are disjoint within this priority block.
    std::unordered_map<ValueId, std::size_t, core::ValueIdHash> byEnable;
    std::vector<std::vector<OperationId>> groups;
    for (const auto op : block.shadows[index].writers) {
        const auto enable = graph_.opOperands(op)[1];
        const auto [group, inserted] = byEnable.try_emplace(enable, groups.size());
        if (inserted) groups.emplace_back();
        groups[group->second].push_back(op);
    }
    for (const auto& writers : groups) {
        if (writers.size() == 1) {
            writer(code, writers.front(), true, slot);
            continue;
        }
        std::vector<Code> enabled;
        for (const auto op : writers) writer(enabled, op, false, slot);
        code.push_back(Code::block("if (" + writerEnable(writers.front()) + ")", std::move(enabled)));
        ++commitSharedEnableGroups_;
    }
}

std::string CpuStEmitContext::buildSparseCommitWord(const sim::CommitBlock& block, std::size_t first,
                                                  std::size_t end, std::size_t wordIndex, bool testEnable) {
    // The only synchronous publishers to the shadow bitmap in a Commit writer
    // are sibling notifications. A pending snapshot is valid if none of those
    // notifications can set a bit in this word while we consume it.
    for (auto index = first; index < end; ++index) {
        const auto current = wordIndex * 64 + index - first;
        for (const auto op : block.shadows[index].writers) {
            const auto& siblings = stateShadows_.at(dialect::grhsim::writerTarget(graph_, op));
            auto sibling = siblings.lower_bound(wordIndex * 64);
            if (sibling != siblings.end() && *sibling == current) ++sibling;
            if (sibling != siblings.end() && *sibling / 64 == wordIndex) return {};
        }
    }

    // Keep the loop and the switch in one function. Extract individual writer
    // bodies when keeping them in the switch would exceed the line budget.
    constexpr std::size_t dispatchLines = 12;
    const auto baseLines = dispatchLines + 4 * (end - first);
    if (baseLines > maxLines_) return {};
    auto linesLeft = maxLines_ - baseLines;
    const auto name = "commit_sparse_word_" + std::to_string(wordIndex);
    Function dispatch{name, "bool* needs_next_round"};
    dispatch.locals = {{"bool*", "needs_next_round", "{}", true}, {"std::uint64_t", "pending"}};
    std::vector<Code> cases;
    for (auto index = first; index < end; ++index) {
        const auto bit = index - first;
        Function action{name + "_bit" + std::to_string(bit), "bool* needs_next_round"};
        action.locals.push_back({"bool*", "needs_next_round", "{}", true});
        inFunction(action, {"commit"}, [&](auto& body) {
            buildCommitShadow(body, block, index, wordIndex * 64 + bit, testEnable);
        });
        std::size_t extraLines = action.locals.size() - 1;
        for (const auto& statement : action.body) extraLines += statement.lines();
        --extraLines; // One statement was reserved for the possible helper call.
        std::vector<Code> arm;
        if (extraLines <= linesLeft) {
            linesLeft -= extraLines;
            dispatch.locals.insert(dispatch.locals.end(), std::make_move_iterator(action.locals.begin() + 1),
                                   std::make_move_iterator(action.locals.end()));
            arm = std::move(action.body);
        } else {
            arm.push_back(Code::line(action.name + "(@needs_next_round@);"));
            addFunction(std::move(action));
        }
        arm.push_back(Code::line("break;"));
        cases.push_back(Code::block("case " + std::to_string(bit) + ":", std::move(arm)));
    }
    const auto word = "commit_shadow_dirty_bits[" + std::to_string(wordIndex) + "]";
    dispatch.body.push_back(Code::line("@pending@ = " + word + ";"));
    dispatch.body.push_back(Code::block("while (@pending@ != 0)", {
        Code::line("const auto bit = std::countr_zero(@pending@);"),
        Code::line("@pending@ &= @pending@ - 1;"),
        Code::line(word + " &= ~(UINT64_C(1) << bit);"),
        Code::block("switch (bit)", std::move(cases))}));
    addFunction(std::move(dispatch));
    emittedSparseCommitWords_.push_back(wordIndex);
    return name;
}

ValueId CpuStEmitContext::commitShadowEnable(const sim::ShadowPartition& shadow) const {
    const auto enable = graph_.opOperands(shadow.writers.front())[1];
    if (constantSources_.contains(enable)) return {};
    for (const auto op : shadow.writers) {
        if (graph_.opOperands(op)[1] != enable) return {};
    }
    return enable;
}

OperationId CpuStEmitContext::commonCommitWordEnable(const sim::CommitBlock& block, std::size_t first,
                                                    std::size_t end) const {
    if (!hoistCommitWordEnable_ || end - first < 2) return {};
    const auto enable = commitShadowEnable(block.shadows[first]);
    if (!enable) return {};
    for (auto index = first + 1; index < end; ++index) {
        if (commitShadowEnable(block.shadows[index]) != enable) return {};
    }
    return block.shadows[first].writers.front();
}

Code CpuStEmitContext::guardCommitShadows(std::vector<Code> body, OperationId writer, const std::string& word,
                                         std::uint64_t mask, bool wholeWord) {
    // The shared enable is stable during Commit. With it low, no writer in
    // this group can publish new dirty bits. Leave the remaining groups live.
    const auto bits = "UINT64_C(" + std::to_string(mask) + ")";
    const auto consumed = wholeWord ? word : word + " & " + bits;
    return Code::conditional(writerEnable(writer), std::move(body), {
        Code::line("if constexpr (WOLVRIX_GRHSIM_PERF) perf_.commitShadowExecCount += std::popcount(" + consumed + ");"),
        Code::line(wholeWord ? word + " = 0;" : word + " &= ~" + bits + ";")});
}

void CpuStEmitContext::buildCommit() {
    buildSiblingShadowFunctions();
    sparseCommitWords_ = selectIndices(options_, "sparse-commit-words", shadowWordMasks_.size());
    const auto dirtyTest = [&](std::string condition) {
        if (commitDirtyHints_) return "__builtin_expect(static_cast<bool>(" + condition + "), false)";
        return condition;
    };
    Function commit{"p_commit", "", "bool"};
    inFunction(commit, {"commit"}, [&](auto& code) {
        local("bool", "nextRound");
        code.push_back(Code::line("@nextRound@ = false;"));
        if (!commitStateSamples_.empty()) code.push_back(Code::line("sample_commit_states();"));
        const auto hasDirty = [&](std::size_t index) -> std::string {
            const auto& block = schedule_.blocks[index];
            if (!shadowCommit_ || block.shadows.empty()) return {};
            const auto first = blockShadowFirstWord_[index];
            const auto words = (block.shadows.size() + 63) / 64;
            if (words == 1) return "commit_shadow_dirty_bits[" + std::to_string(first) + "]";
            const auto offset = "commit_shadow_dirty_bits.begin() + ";
            return "commit_shadows_pending(" + std::string(offset) + std::to_string(first) +
                ", " + offset + std::to_string(first + words) + ")";
        };
        const auto blockCall = [](std::size_t index) {
            return Code::line("commit_block_" + std::to_string(index) + "(&@nextRound@);");
        };
        for (std::size_t index = 0; index < schedule_.blocks.size();) {
            const auto& block = schedule_.blocks[index];
            if (block.levelSensitive) {
                code.push_back(blockCall(index++));
                continue;
            }
            if (block.edges.empty()) {
                ++index;
                continue;
            }
            std::string condition;
            for (const auto edge : block.edges) {
                if (!condition.empty()) condition += " || ";
                condition += fireExpression(edge);
            }
            const auto first = index++;
            if (groupCommitEvents_) {
                while (index < schedule_.blocks.size() && !schedule_.blocks[index].levelSensitive &&
                       schedule_.blocks[index].edges == block.edges) ++index;
            }
            if (index == first + 1) {
                if (const auto dirty = hasDirty(first); !dirty.empty())
                    condition = "(" + condition + ") && " + dirtyTest(dirty);
                code.push_back(Code::block("if (" + condition + ")", {blockCall(first)}));
                continue;
            }
            // Commit only writes states and pending bits. Fire values are
            // fixed until Event runs again, while each dirty test must see
            // synchronous publications from the preceding blocks.
            std::vector<Code> calls;
            for (auto member = first; member < index; ++member) {
                auto dirty = hasDirty(member);
                if (dirty.empty()) calls.push_back(blockCall(member));
                else calls.push_back(Code::block("if (" + dirtyTest(std::move(dirty)) + ")", {blockCall(member)}));
            }
            code.push_back(Code::block("if (" + condition + ")", std::move(calls)));
            groupedCommitEventGuards_ += index - first - 1;
        }
        code.push_back(Code::line("return @nextRound@;", true));
    });

    for (std::size_t index = 0; index < schedule_.blocks.size(); ++index) {
        const auto& block = schedule_.blocks[index];
        if (!block.levelSensitive && block.edges.empty()) continue;
        Function function{"commit_block_" + std::to_string(index), "bool* needs_next_round"};
        function.locals.push_back({"bool*", "needs_next_round", "{}", true});
        std::map<std::size_t, std::string> sparseFunctions;
        std::map<std::size_t, OperationId> sharedEnables;
        if (shadowCommit_ && (!sparseCommitWords_.empty() || hoistCommitWordEnable_) &&
            !block.levelSensitive && !block.edges.empty()) {
            const auto base = blockShadowFirstWord_[index];
            for (std::size_t first = 0; first < block.shadows.size(); first += 64) {
                const auto wordIndex = base + first / 64;
                const auto end = std::min(first + 64, block.shadows.size());
                const auto commonEnable = commonCommitWordEnable(block, first, end);
                if (commonEnable) sharedEnables.emplace(first, commonEnable);
                if (sparseCommitWords_.empty() || !sparseCommitWords_[wordIndex]) continue;
                auto name = buildSparseCommitWord(block, first, end, wordIndex, !commonEnable);
                if (!name.empty()) sparseFunctions.emplace(first, std::move(name));
            }
        }
        inFunction(function, {"commit"}, [&](auto& code) {
            code.push_back(Code::line("GRHSIM_PERF_COUNT(commitBatchExecCount);"));
            if (shadowCommit_ && !block.shadows.empty() && !block.levelSensitive) {
                const auto base = blockShadowFirstWord_[index];
                for (std::size_t begin = 0; begin < block.shadows.size(); begin += 64) {
                    const auto word = "commit_shadow_dirty_bits[" + std::to_string(base + begin / 64) + "]";
                    const auto commonEnable = sharedEnables.find(begin);
                    const bool testEnable = commonEnable == sharedEnables.end();
                    std::vector<Code> activeShadows;
                    if (const auto sparse = sparseFunctions.find(begin); sparse != sparseFunctions.end()) {
                        activeShadows.push_back(Code::line(sparse->second + "(@needs_next_round@);"));
                    } else {
                        const auto end = std::min(begin + 64, block.shadows.size());
                        const auto makeShadow = [&](std::size_t i, bool testWriterEnable) {
                            const auto bits = "UINT64_C(" + std::to_string(std::uint64_t{1} << (i % 64)) + ")";
                            std::vector<Code> dirty{Code::line(word + " &= ~" + bits + ";")};
                            buildCommitShadow(dirty, block, i, base * 64 + i, testWriterEnable);
                            return Code::block("if (" + dirtyTest(word + " & " + bits) + ")", std::move(dirty));
                        };
                        for (auto first = begin; first < end;) {
                            auto last = first + 1;
                            if (hoistCommitWordEnable_ && testEnable) {
                                const auto enable = commitShadowEnable(block.shadows[first]);
                                while (enable && last < end && commitShadowEnable(block.shadows[last]) == enable) ++last;
                            }
                            if (last == first + 1) {
                                activeShadows.push_back(makeShadow(first, testEnable));
                            } else {
                                std::vector<Code> groupedShadows;
                                std::uint64_t mask = 0;
                                for (auto i = first; i < last; ++i) {
                                    groupedShadows.push_back(makeShadow(i, false));
                                    mask |= std::uint64_t{1} << (i % 64);
                                }
                                activeShadows.push_back(guardCommitShadows(
                                    std::move(groupedShadows), block.shadows[first].writers.front(), word, mask, false));
                                ++hoistedCommitSubwordEnables_;
                            }
                            first = last;
                        }
                    }
                    if (!testEnable) {
                        activeShadows = {guardCommitShadows(std::move(activeShadows), commonEnable->second, word, 0, true)};
                        ++hoistedCommitWordEnables_;
                    }
                    code.push_back(Code::block("if (" + dirtyTest(word) + ")", std::move(activeShadows)));
                }
                return;
            }
            std::vector<Code> segment;
            std::size_t word = 0;
            std::uint64_t mask = 0;
            const auto finishSegment = [&] {
                if (!mask) return;
                const auto flags = "writer_enable_words[" + std::to_string(word) + "]";
                const auto enabled = "(" + flags + " & UINT64_C(" + std::to_string(mask) + "))";
                code.push_back(Code::line("if constexpr (WOLVRIX_GRHSIM_PERF) perf_.commitEnableWordSkips += !" + enabled + ";"));
                code.push_back(Code::block("if (" + enabled + ")", std::move(segment)));
                ++commitEnableSegments_;
                segment.clear();
                mask = 0;
            };
            for (const auto op : block.writers) {
                const auto bit = writerEnableOrdinal_.find(op);
                if (bit == writerEnableOrdinal_.end()) {
                    finishSegment();
                    writer(code, op);
                } else {
                    if (mask && word != bit->second / 64) finishSegment();
                    word = bit->second / 64;
                    mask |= std::uint64_t{1} << (bit->second % 64);
                    writer(segment, op);
                }
            }
            finishSegment();
        });
        addFunction(std::move(function));
    }
    addFunction(std::move(commit));
}

void CpuStEmitContext::buildOutput() {
    for (const auto op : deferredTasks_) {
        Function call{outputTaskName(op)};
        inFunction(call, {"output"}, [&](auto& code) {
            OperationScope origin(currentOperation_, op);
            CodeOrigin annotation{code, code.size(), "o" + std::to_string(op.index), operationDescription(op)};
            countOperation(code, op, "deferred-effect");
            emitTaskCall(code, op);
        });
        addFunction(std::move(call));
    }
    Function output{"p_output"};
    inFunction(output, {"output"}, [&](auto& code) {
        if (members_.contains({"output"})) for (const auto op : topological(members_.at({"output"}))) operation(code, op);
        for (const auto& port : outputs_)
            copy(code, "this->" + identifier(port.name), graph_.valueLogicalType(port.value), read(port.value), graph_.valueLogicalType(port.value));
        if (hasMonitor_) {
            const auto active = fieldRef(kSystemState, "active_monitor_site");
            const auto pending = fieldRef(kSystemState, "monitor_report_pending");
            code.push_back(Code::block("if (" + pending + ")", {
                Code::line("(this->*" + active + ")();"),
                Code::line(pending + " = false;")
            }));
        }
        if (hasStrobe_) {
            const auto queue = fieldRef(kSystemState, "pending_strobe_calls");
            const auto index = local("std::size_t", "strobeIndex");
            code.push_back(Code::block("for (" + index + " = 0; " + index + " < " + queue + ".size(); ++" + index + ")", {
                Code::line("(this->*" + queue + "[" + index + "])();")
            }));
            code.push_back(Code::line(queue + ".clear();"));
        }
    });
    addFunction(std::move(output));
}

void CpuStEmitContext::buildConstantSources() {
    // Definitions alone do not construct the local static. The original
    // constant operation remains the first call in each execution path.
    for (const auto op : graph_.operations()) {
        if (graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::constant) continue;
        const auto id = graph_.opResults(op)[0];
        const auto array = constantArrays_.find(id);
        const auto string = constantStrings_.find(id);
        if (array == constantArrays_.end() && string == constantStrings_.end()) continue;
        const auto type = graph_.valueLogicalType(id);
        const auto cpp = cppType(type);
        Function function{array != constantArrays_.end() ? array->second : string->second, "", "const " + cpp + "&"};
        if (array != constantArrays_.end()) {
            const auto base = bits(attr(op, "constValue"), type.width, type.isSigned);
            const auto leaf = leafType(type);
            auto initializer = [&](auto&& self, std::size_t axis, int64_t& offset) -> std::string {
                if (axis == type.shape.size()) {
                    const auto value = literal(base.slice(offset + leaf.width - 1, offset), leaf);
                    offset += leaf.width;
                    return value;
                }
                std::string result = "{{";
                for (int64_t i = 0; i < type.shape[axis]; ++i) {
                    if (i != 0) result += ", ";
                    result += self(self, axis + 1, offset);
                }
                return result + "}}";
            };
            int64_t offset = 0;
            function.body.push_back(Code::line("static const " + cpp + " value" + initializer(initializer, 0, offset) + ";"));
        } else {
            function.body.push_back(Code::line("static const std::string value(" + quote(attr(op, "constValue")) + ");"));
        }
        function.body.push_back(Code::line("return value;", true));
        {
            const CodeOrigin origin{function.body, 0, "o" + std::to_string(op.index), operationDescription(op)};
        }
        addFunction(std::move(function));
    }
}

void CpuStEmitContext::buildInit() {
    Function init{"init"};
    inFunction(init, {}, [&](auto& code) {
        if (!counterSnapshot_.empty()) {
            code.push_back(Code::line("opExecCounts_.fill(0);"));
            code.push_back(Code::line("opExecEvals_ = 0;"));
        }
        if (singleClock_) {
            if (!startupResetWrites_.empty()) code.push_back(Code::line("first_step_ = true;"));
            code.push_back(Code::line("compute_interrupted_ = false;"));
            code.push_back(Code::line("pending_next_copy_count_ = 0;"));
            code.push_back(Code::line("next_active_bits.fill(0);"));
            for (const auto state : nextStates_) if (rowNextStates_.contains(state))
                code.push_back(Code::line(nextArrayRows(state) + ".clear();"));
            if (!scalarNextGroups_.empty()) code.push_back(Code::line("scalar_next_dirty_.fill(0);"));
        }
        code.push_back(Code::line("perf_ = {};"));
        code.push_back(Code::line("snTimeTicks_.fill(0);"));
        code.push_back(Code::line("snTimeFires_.fill(0);"));
        code.push_back(Code::line("if constexpr (WOLVRIX_GRHSIM_SN_TIMING) computeActivitySteps_.clear();"));
        code.push_back(Code::line("compute_partition_pending_bits.fill(UINT8_MAX);"));
        if (const auto tail = computeOwners_.size() % 8)
            code.push_back(Code::line("compute_partition_pending_bits.back() = UINT8_C(" +
                std::to_string((std::uint32_t{1} << tail) - 1) + ");"));
        if (!writerEnableOrdinal_.empty()) code.push_back(Code::line("writer_enable_words.fill(0);"));
        if (!commitStateSamples_.empty()) code.push_back(Code::line("commit_state_sample_dirty_bits.fill(UINT64_MAX);"));
        if (!shadowWordMasks_.empty()) {
            code.push_back(Code::line("commit_shadow_dirty_bits.fill(UINT64_MAX);"));
            for (std::size_t word = 0; word < shadowWordMasks_.size(); ++word)
                if (shadowWordMasks_[word] != ~std::uint64_t{})
                    code.push_back(Code::line("commit_shadow_dirty_bits[" + std::to_string(word) +
                        "] = UINT64_C(" + std::to_string(shadowWordMasks_[word]) + ");"));
        }
        if (fields_.contains(std::string(kSystemState))) code.push_back(Code::line(std::string(kSystemState) + " = {};"));
        if (hasRandomState_)
            code.push_back(Code::line(fieldRef(kSystemState, "random_generator") + " = UINT64_C(0x6a09e667f3bcc909);"));
        const auto resetPort = [&](const core::Port& port) {
            const auto target = "this->" + identifier(port.name);
            if (graph_.valueType(port.value) == core::ValueType::String)
                code.push_back(Code::line(target + ".clear();"));
            else code.push_back(Code::line("std::memset(&" + target + ", 0, sizeof(" + target + "));"));
        };
        for (const auto& port : inputs_) resetPort(port);
        for (const auto& port : outputs_) resetPort(port);
        for (const auto& [store, fields] : fields_) {
            if (store == kCommittedState || store == kEdgeHistory || store == kSystemState ||
                store == kNextState || store == "next_array_rows") continue;
            for (const auto& field : fieldLayouts_.at(store).physicalFields) {
                const auto target = store + "." + field.name;
                if (field.type == "std::string") code.push_back(Code::line(target + ".clear();"));
                else if (field.type.find("std::string") != std::string::npos) code.push_back(Code::line(target + ".fill({});"));
                else code.push_back(Code::line("std::memset(&" + target + ", 0, sizeof(" + target + "));"));
            }
        }
        if (singleClock_) code.push_back(Code::line(rootClockSample_ + " = 1;"));
        for (const auto state : states_) {
            OperationScope origin(currentOperation_, state);
            CodeOrigin annotation{code, code.size(), "o" + std::to_string(state.index),
                "initialize state; " + operationDescription(state)};
            const auto type = dialect::grh::stateLogicalType(graph_, state);
            const auto element = leafType(type);
            const auto slot = stateRef(state);
            code.push_back(Code::line("std::memset(&" + slot + ", 0, sizeof(" + slot + "));"));
            const auto rows = type.width / element.width;
            std::vector<std::pair<int64_t, int64_t>> covered;
            bool dirty = false;
            for (const auto& step : dialect::grh::stateInitSpec(graph_, state)) {
                const auto first = step.start.value_or(0), count = step.count.value_or(rows - first);
                const auto finish = first + count;
                if (first < 0 || first > rows || count < 0 || count > rows - first) throw std::invalid_argument("CPU initializer range exceeds state");
                if (step.kind == dialect::grh::InitKind::Constant) {
                    covered.emplace_back(0, rows);
                    const auto value = bits(step.value, type.width, type.isSigned);
                    if (value == 0 && !dirty) continue;
                    for (int64_t i = 0; i < rows; ++i) {
                        const auto cell = type.shape.empty() ? slot : row(slot, type.shape, std::to_string(i));
                        code.push_back(Code::line(cell + " = " + literal(value.slice((i + 1) * element.width - 1, i * element.width), element) + ";"));
                    }
                    dirty = true;
                } else if (step.kind == dialect::grh::InitKind::Fill || step.kind == dialect::grh::InitKind::Random) {
                    covered.emplace_back(first, finish);
                    const bool random = step.kind == dialect::grh::InitKind::Random || step.random;
                    const auto value = random ? slang::SVInt(element.width, 0, element.isSigned) : bits(step.value, element.width, element.isSigned);
                    if (!random && value == 0 && !dirty) continue;
                    const auto index = temporary("std::size_t", "leaf_index");
                    const auto cell = type.shape.empty() ? slot : row(slot, type.shape, index);
                    std::string rng;
                    if (step.seed) {
                        rng = temporary("std::uint64_t", "initial_rng");
                        code.push_back(Code::line(rng + " = UINT64_C(" + std::to_string(uint64_t(*step.seed)) + ");"));
                    } else if (random) rng = fieldRef(kSystemState, "random_generator");
                    std::vector<Code> fill;
                    if (random && element.width > 64) {
                        fill.push_back(Code::line(cell + " = 0;"));
                        for (int64_t shift = 0; shift < element.width; shift += 64)
                            fill.push_back(Code::line(cell + " |= static_cast<" + unsignedType(element.width) + ">(random_next(" + rng + ")) << " + std::to_string(shift) + ";"));
                        fill.push_back(Code::line(cell + " = " + clean(cell, element) + ";"));
                    } else fill.push_back(Code::line(cell + " = " + (random ? clean("random_next(" + rng + ")", element) : literal(value, element)) + ";"));
                    code.push_back(Code::block("for (" + index + " = " + std::to_string(first) + "; " + index + " < " + std::to_string(finish) + "; ++" + index + ")", std::move(fill)));
                    dirty = true;
                } else if (step.kind == dialect::grh::InitKind::Readmem) {
                    std::ifstream stream(step.file, std::ios::binary);
                    if (!stream) throw std::invalid_argument("CPU readmem failed to open: " + step.file);
                    const std::string text{std::istreambuf_iterator<char>(stream), {}};
                    if (stream.bad()) throw std::invalid_argument("CPU readmem failed to read: " + step.file);
                    uint64_t hash = 14695981039346656037ull;
                    for (const unsigned char ch : text) { hash ^= ch; hash *= 1099511628211ull; }
                    initFiles_[step.file] = std::to_string(hash);
                    std::vector<std::string> tokens; std::string error;
                    if (!tokenizeReadmemText(text, tokens, error)) throw std::invalid_argument(step.file + ": " + error);
                    std::size_t address = first;
                    for (const auto& token : tokens) {
                        if (token.starts_with('@')) {
                            const auto parsed = parseReadmemAddress(std::string_view(token).substr(1));
                            if (!parsed) throw std::invalid_argument("Invalid readmem address in " + step.file + ": " + token);
                            address = *parsed; continue;
                        }
                        bool digit = false;
                        for (const unsigned char ch : token) {
                            if (ch == '_') continue;
                            if (ch != 'x' && ch != 'X' && ch != 'z' && ch != 'Z' && ch != '?' &&
                                !(step.format == "hex" ? std::isxdigit(ch) : ch == '0' || ch == '1'))
                                throw std::invalid_argument("Invalid readmem data in " + step.file + ": " + token);
                            digit = true;
                        }
                        if (!digit) throw std::invalid_argument("Empty readmem token in " + step.file);
                        if (address >= std::size_t(first) && address < std::size_t(finish)) {
                            auto value = slang::SVInt::fromString(std::to_string(element.width) + (step.format == "hex" ? "'h" : "'b") + token);
                            value.flattenUnknowns();
                            const auto cell = row(slot, type.shape, std::to_string(address));
                            code.push_back(Code::line(cell + " = " + literal(value, element) + ";"));
                            covered.emplace_back(address, address + 1);
                        }
                        if (address != SIZE_MAX) ++address;
                    }
                    dirty = true;
                }
            }
            std::sort(covered.begin(), covered.end()); int64_t end = 0;
            for (const auto& [first, last] : covered) { if (first > end) break; end = std::max(end, last); }
            if (end != rows) throw std::invalid_argument("CPU initializer leaves uncovered rows: " + std::string(graph_.getOperation(state).symbolText()));
            if (nextOrdinals_.contains(state) && !inPlaceNextArrays_.contains(state))
                code.push_back(Code::line(nextStateRef(state) + " = " + slot + ";"));
        }
        for (const auto edge : edges_) {
            CodeOrigin annotation{code, code.size(), "o" + std::to_string(edge.index),
                "initialize edge detector history; " + operationDescription(edge)};
            code.push_back(Code::line(fieldRef(kEdgeHistory, name(edge)) + " = " +
                (bits(attr(edge, "prevInit"), 1, false).getRawPtr()[0] ? "true" : "false") + ";"));
        }
        if (waveform_) code.push_back(Code::line("waveform_time_ = 0;"));
    }); addFunction(std::move(init), true);
}

void CpuStEmitContext::buildRuntime() {
    const auto line = [](std::string text) { return Code::line(std::move(text)); };
    const auto block = [](std::string text, std::vector<Code> body) { return Code::block(std::move(text), std::move(body)); };
    Function random{"random_next", "std::uint64_t &rng", "std::uint64_t"};
    random.locals = {{"std::uint64_t", "z"}};
    random.body = {line("@z@ = (rng += UINT64_C(0x9e3779b97f4a7c15));"),
        line("@z@ = (@z@ ^ (@z@ >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);"),
        line("@z@ = (@z@ ^ (@z@ >> 27)) * UINT64_C(0x94d049bb133111eb);"),
        Code::line("return @z@ ^ (@z@ >> 31);", true)};
    addFunction(std::move(random));
    Function clock{"profile_clock", "", "std::uint64_t", true};
    clock.locals = {{"unsigned", "aux"}};
    clock.body = {Code::line("return GRHSIM_PROFILE_CLOCK(@aux@);", true)};
    addFunction(std::move(clock));
    if (!hasTasks_) return;
    Function u64{"task_u64", "TaskArg arg", "std::uint64_t"};
    u64.locals = {{"std::uint64_t", "result"}};
    u64.body = {line("std::memcpy(&@result@, arg.data, std::min(arg.bytes, sizeof(@result@)));"), Code::line("return @result@;", true)};
    addFunction(std::move(u64));
    Function number{"task_number", "TaskArg arg, unsigned base, bool signedMode", "std::string"};
    number.locals = {{"TaskArg", "arg", "{}", true}, {"unsigned", "base", "{}", true}, {"bool", "signedMode", "{}", true},
        {"std::vector<unsigned char>", "bytes"}, {"std::string", "text"}, {"bool", "negative"}, {"unsigned", "carry"},
        {"std::size_t", "i"}, {"std::size_t", "n"}, {"unsigned", "remainder"}, {"unsigned", "next"}};
    number.body = {
        line("@bytes@.resize((@arg@.width + 7) / 8);"), line("std::memcpy(@bytes@.data(), @arg@.data, @bytes@.size());"),
        line("@negative@ = @signedMode@ && @arg@.isSigned && ((@bytes@.back() >> ((@arg@.width - 1) % 8)) & 1);"),
        block("if (@negative@)", {line("@carry@ = 1;"),
            block("for (@i@ = 0; @i@ < @bytes@.size(); ++@i@)", {
                line("@next@ = static_cast<unsigned char>(~@bytes@[@i@]) + @carry@;"),
                line("@bytes@[@i@] = static_cast<unsigned char>(@next@);"), line("@carry@ = @next@ >> 8;")
            })}),
        line("@bytes@.back() &= static_cast<unsigned char>(255u >> ((8 - @arg@.width % 8) % 8));"),
        line("@n@ = @bytes@.size();"),
        block("while (@n@ != 0)", {
            line("@remainder@ = 0;"),
            block("for (@i@ = @n@; @i@ > 0; --@i@)", {
                line("@next@ = (@remainder@ << 8) | @bytes@[@i@ - 1];"),
                line("@bytes@[@i@ - 1] = static_cast<unsigned char>(@next@ / @base@);"),
                line("@remainder@ = @next@ % @base@;")
            }),
            line("@text@.push_back(\"0123456789abcdef\"[@remainder@]);"),
            block("while (@n@ && @bytes@[@n@ - 1] == 0)", {line("--@n@;")})
        }),
        line("if (@text@.empty()) @text@ = \"0\";"), line("if (@negative@) @text@.push_back('-');"),
        line("std::reverse(@text@.begin(), @text@.end());"), Code::line("return @text@;", true)
    }; addFunction(std::move(number));
    Function defaultText{"task_default", "TaskArg arg", "std::string"};
    defaultText.locals = {{"TaskArg", "arg", "{}", true}, {"std::string", "text"}, {"std::ostringstream", "stream"}};
    defaultText.body = {
        block("if (@arg@.kind == 'l')", {line("@text@ = task_number(@arg@, 10, true);")}),
        block("if (@arg@.kind == 's')", {line("@text@ = *static_cast<const std::string*>(@arg@.data);")}),
        block("if (@arg@.kind == 'r')", {line("@stream@ << *static_cast<const double*>(@arg@.data);"), line("@text@ = @stream@.str();")}),
        Code::line("return @text@;", true)
    }; addFunction(std::move(defaultText));
    Function formatOne{"task_format_one", "TaskArg arg, char spec, int width, int precision, bool left, bool zero", "std::string"};
    formatOne.locals = {{"TaskArg", "arg", "{}", true}, {"char", "spec", "{}", true}, {"int", "width", "{}", true},
        {"int", "precision", "{}", true}, {"bool", "left", "{}", true}, {"bool", "zero", "{}", true},
        {"std::string", "text"}, {"unsigned", "base"}, {"double", "real"}, {"std::string", "format"},
        {"int", "size"}, {"std::size_t", "i"}, {"std::string", "padding"}};
    formatOne.body = {
        line("@text@ = task_default(@arg@);"),
        block("if (@arg@.kind == 'l')", {
            line("@base@ = (@spec@ == 'b') ? 2 : (@spec@ == 'o') ? 8 : (@spec@ == 'h' || @spec@ == 'x' || @spec@ == 'H' || @spec@ == 'X') ? 16 : 10;"),
            line("@text@ = task_number(@arg@, @base@, @spec@ != 'u' && @spec@ != 't' && @base@ == 10);")
        }),
        block("if (@spec@ == 'H' || @spec@ == 'X')", {
            block("for (@i@ = 0; @i@ < @text@.size(); ++@i@)", {line("@text@[@i@] = static_cast<char>(std::toupper(static_cast<unsigned char>(@text@[@i@])));")})
        }),
        line("if (@spec@ == 'c') @text@.assign(1, static_cast<char>(task_u64(@arg@) & 255));"),
        block("if (@spec@ == 'f' || @spec@ == 'F' || @spec@ == 'e' || @spec@ == 'E' || @spec@ == 'g' || @spec@ == 'G')", {
            line("@real@ = @arg@.kind == 'r' ? *static_cast<const double*>(@arg@.data) : static_cast<double>(task_u64(@arg@));"),
            line("@format@ = std::string(\"%.*\") + @spec@;"),
            line("@size@ = std::snprintf(nullptr, 0, @format@.c_str(), @precision@ < 0 ? 6 : @precision@, @real@);"),
            line("if (@size@ < 0) throw std::runtime_error(\"task real formatting failed\");"),
            line("@text@.resize(static_cast<std::size_t>(@size@) + 1);"),
            line("std::snprintf(@text@.data(), @text@.size(), @format@.c_str(), @precision@ < 0 ? 6 : @precision@, @real@);"),
            line("@text@.resize(static_cast<std::size_t>(@size@));")
        }),
        block("if (@width@ > 0 && static_cast<std::size_t>(@width@) > @text@.size())", {
            line("@padding@.assign(static_cast<std::size_t>(@width@) - @text@.size(), @zero@ && !@left@ ? '0' : ' ');"),
            line("@text@ = @left@ ? @text@ + @padding@ : @padding@ + @text@;")
        }), Code::line("return @text@;", true)
    }; addFunction(std::move(formatOne));
    Function digits{"task_digits", "const std::string_view *format, std::size_t *position", "int"};
    digits.locals = {{"const std::string_view*", "format", "{}", true}, {"std::size_t*", "position", "{}", true}, {"int", "number"}};
    digits.body = {block("while (*@position@ < @format@->size() && std::isdigit(static_cast<unsigned char>((*@format@)[*@position@])))", {
        line("if (@number@ > 1000000) throw std::runtime_error(\"task format width/precision exceeds limit\");"),
        line("@number@ = @number@ * 10 + ((*@format@)[*@position@] - '0');"), line("++*@position@;")
    }), Code::line("return @number@;", true)}; addFunction(std::move(digits));
    Function spec{"task_spec", "const std::string_view *format, std::size_t *position, std::span<const TaskArg> args, std::size_t *argument", "std::string"};
    spec.locals = {{"const std::string_view*", "format", "{}", true}, {"std::size_t*", "position", "{}", true},
        {"std::span<const TaskArg>", "args", "{}", true}, {"std::size_t*", "argument", "{}", true},
        {"bool", "left"}, {"bool", "zero"}, {"int", "width"}, {"int", "precision", "{-1}"}, {"char", "spec"}, {"std::string", "text"}};
    spec.body = {
        line("++*@position@;"),
        block("while (*@position@ < @format@->size() && ((*@format@)[*@position@] == '-' || (*@format@)[*@position@] == '0'))", {
            line("@left@ |= (*@format@)[*@position@] == '-';"), line("@zero@ |= (*@format@)[*@position@] == '0';"), line("++*@position@;")
        }), line("@width@ = task_digits(@format@, @position@);"),
        block("if (*@position@ < @format@->size() && (*@format@)[*@position@] == '.')", {
            line("++*@position@;"), line("@precision@ = task_digits(@format@, @position@);")
        }),
        block("while (*@position@ < @format@->size() && ((*@format@)[*@position@] == 'l' || (*@format@)[*@position@] == 'L' || (*@format@)[*@position@] == 'z'))", {line("++*@position@;")}),
        block("if (*@position@ < @format@->size())", {
            line("@spec@ = (*@format@)[*@position@];"),
            block("if (@spec@ == 'm')", {line("@text@ = \"top\";")}),
            block("if (@spec@ == '%')", {line("@text@ = \"%\";")}),
            block("if (@spec@ != 'm' && @spec@ != '%')", {
                line("@text@ = (*@argument@ < @args@.size()) ? task_format_one(@args@[(*@argument@)++], @spec@, @width@, @precision@, @left@, @zero@) : std::string(\"%\") + @spec@;")
            })
        }), Code::line("return @text@;", true)
    }; addFunction(std::move(spec));
    Function message{"task_message", "std::span<const TaskArg> args", "std::string"};
    message.locals = {{"std::span<const TaskArg>", "args", "{}", true}, {"std::string", "text"}, {"std::size_t", "i"},
        {"std::size_t", "argument", "{1}"}, {"std::string_view", "formatView"}, {"const std::string_view*", "format"}};
    message.body = {
        block("if (!@args@.empty() && (@args@[0].kind == 's' || @args@[0].kind == 'f'))", {
            line("@formatView@ = @args@[0].kind == 'f' ? std::string_view(static_cast<const char*>(@args@[0].data), @args@[0].bytes) : std::string_view(*static_cast<const std::string*>(@args@[0].data));"),
            line("@format@ = &@formatView@;"),
            block("for (@i@ = 0; @i@ < @format@->size(); ++@i@)", {
                line("@text@ += ((*@format@)[@i@] == '%') ? task_spec(@format@, &@i@, @args@, &@argument@) : std::string(1, (*@format@)[@i@]);")
            })
        }),
        block("if (!@args@.empty() && @args@[0].kind != 's' && @args@[0].kind != 'f')", {
            block("for (@i@ = 0; @i@ < @args@.size(); ++@i@)", {
                line("if (@i@) @text@.push_back(' ');"), line("@text@ += task_default(@args@[@i@]);")
            })
        }), Code::line("return @text@;", true)
    }; addFunction(std::move(message));
    Function driver{"system_task", "std::string_view name, std::initializer_list<TaskArg> items"};
    driver.locals = {{"std::string_view", "name", "{}", true}, {"std::initializer_list<TaskArg>", "items", "{}", true},
        {"std::span<const TaskArg>", "args"}, {"std::ostream*", "stream"}, {"std::uint64_t", "handle"},
        {"bool", "terminal"}, {"int", "exitCode"}, {"std::string", "text"}};
    driver.body = {
        line("@args@ = std::span<const TaskArg>(@items@.begin(), @items@.size());"),
        line("@stream@ = (@name@ == \"warning\" || @name@ == \"error\" || @name@ == \"fatal\") ? &std::cerr : &std::cout;"),
        block("if (@name@ == \"fwrite\" || @name@ == \"fdisplay\")", {
            line("if (@args@.empty()) throw std::runtime_error(\"CPU file task is missing its handle\");"),
            line("@handle@ = task_u64(@args@.front());"), line("@args@ = @args@.subspan(1);"),
            line("if (@handle@ != 1 && @handle@ != UINT64_C(0x80000001) && @handle@ != 2 && @handle@ != UINT64_C(0x80000002)) throw std::runtime_error(\"CPU file handle is not implemented\");"),
            line("@stream@ = (@handle@ == 1 || @handle@ == UINT64_C(0x80000001)) ? &std::cout : &std::cerr;")
        }),
        line("@terminal@ = @name@ == \"fatal\" || @name@ == \"finish\" || @name@ == \"stop\";"),
        line("@exitCode@ = @name@ == \"fatal\" ? 1 : 0;"),
        block("if (@terminal@ && !@args@.empty() && @args@.front().kind == 'l')", {
            line("@exitCode@ = static_cast<int>(task_u64(@args@.front()));"), line("@args@ = @args@.subspan(1);")
        }), line("@text@ = task_message(@args@);"),
        line("if (@name@ == \"info\" || @name@ == \"warning\" || @name@ == \"error\" || @name@ == \"fatal\") @text@ = \"[\" + std::string(@name@) + \"] \" + @text@;"),
        block("if (!@terminal@ || !@text@.empty())", {
            line("*@stream@ << @text@;"), line("if (@name@ != \"write\" && @name@ != \"fwrite\") *@stream@ << '\\n';")
        }),
        block("if (@terminal@)", {line("std::cout.flush();"), line("std::cerr.flush();"), line("std::exit(@exitCode@);")})
    }; addFunction(std::move(driver));
}

void CpuStEmitContext::buildObservers() {
    if (!counterSnapshot_.empty()) {
        Function counts{"dump_execution_counts", "std::FILE *stream", "void", true};
        counts.locals = {{"std::FILE*", "stream", "{}", true}, {"std::size_t", "i"}, {"std::uint64_t", "total"}};
        counts.body = {Code::block("if (@stream@)", {
            Code::line("std::fputs(" + quote("grhsim-execution-counts.v1\t__GRHSIM_EXECUTION_BINDING__\n") + ", @stream@);"),
            Code::line("std::fprintf(@stream@, \"evals\\t%llu\\n\", static_cast<unsigned long long>(opExecEvals_));"),
            Code::line("@total@ = 0;"),
            Code::block("for (@i@ = 0; @i@ < opExecCounts_.size(); ++@i@)", {
                Code::line("std::fprintf(@stream@, \"%llu\\t%llu\\n\", static_cast<unsigned long long>(@i@), static_cast<unsigned long long>(opExecCounts_[@i@]));"),
                Code::line("@total@ += opExecCounts_[@i@];")
            }),
            Code::line("std::fprintf(@stream@, \"total\\t%llu\\nend\\t%llu\\n\", static_cast<unsigned long long>(@total@), static_cast<unsigned long long>(opExecCounts_.size()));")
        })};
        addFunction(std::move(counts), true);
    }
    Function dump{"dumpState", "std::FILE *stream", "void", true};
    dump.locals.push_back({"std::FILE*", "stream", "{}", true});
    inFunction(dump, {}, [&](auto& code) {
        std::vector<Code> body;
        const auto dumpValue = [&](const std::string& label, const std::string& value, const LogicalType& type) {
            body.push_back(Code::line("std::fputs(" + quote(label + "=") + ", @stream@);"));
            if (type.kind == core::ValueType::String) body.push_back(Code::line("std::fputs(" + value + ".c_str(), @stream@);"));
            else if (type.kind == core::ValueType::Real) {
                const auto raw = temporary("std::uint64_t", "real_bit_image");
                body.push_back(Code::line("std::memcpy(&" + raw + ", &" + value + ", sizeof(" + raw + "));"));
                body.push_back(Code::line("std::fprintf(@stream@, \"%016llx\", static_cast<unsigned long long>(" + raw + "));"));
            } else {
                const auto element = leafType(type);
                const auto rows = type.width / element.width;
                const auto i = temporary("std::size_t", "leaf_index");
                const auto cell = type.shape.empty() ? value : row(value, type.shape, "(" + i + " - 1)");
                std::vector<Code> print;
                if (element.width == 1 && !element.isSigned) print.push_back(Code::line("std::fprintf(@stream@, \"%u\", " + cell + " ? 1u : 0u);"));
                else if (element.width <= 64) print.push_back(Code::line("std::fprintf(@stream@, \"%0*llx\", int(sizeof(" + cell + ") * 2), static_cast<unsigned long long>(static_cast<" + unsignedType(element.width) + ">(" + cell + ")));"));
                else {
                    const auto word = temporary("std::size_t", "leaf_index");
                    print.push_back(Code::block("for (" + word + " = " + std::to_string((element.width + 63) / 64) + "; " + word + " > 0; --" + word + ")", {
                        Code::line("std::fprintf(@stream@, \"%016llx\", static_cast<unsigned long long>(" + cell + " >> ((" + word + " - 1) * 64)));")
                    }));
                }
                body.push_back(Code::block("for (" + i + " = " + std::to_string(rows) + "; " + i + " > 0; --" + i + ")", std::move(print)));
            }
            body.push_back(Code::line("std::fputc('\\n', @stream@);"));
        };
        for (const auto& port : inputs_) dumpValue("input/" + port.name, "this->" + identifier(port.name), graph_.valueLogicalType(port.value));
        for (const auto& port : outputs_) dumpValue("output/" + port.name, "this->" + identifier(port.name), graph_.valueLogicalType(port.value));
        for (const auto state : states_) dumpValue("state/" + std::string(graph_.getOperation(state).symbolText()), stateRef(state), dialect::grh::stateLogicalType(graph_, state));
        code.push_back(Code::block("if (@stream@)", std::move(body)));
    }); addFunction(std::move(dump), true);
    Function counters{"perf_counters", "", class_ + "::PerfCounters", true};
    counters.body = {Code::line("return perf_;", true)}; addFunction(std::move(counters), true);
    Function enableProfile{"set_runtime_profile_enabled", "bool enabled"};
    enableProfile.body = {
        Code::line("profileEnabled_ = enabled;"),
        Code::line("if constexpr (WOLVRIX_GRHSIM_SN_TIMING) computeActivityEnabled_ = enabled && std::getenv(\"WOLVRIX_GRHSIM_COMPUTE_PROFILE\");")
    };
    addFunction(std::move(enableProfile), true);
    Function profile{"dump_runtime_profile", "", "void", true};
    profile.locals = {{"std::FILE*", "out", "{stderr}"}, {"const char*", "path"}, {"std::size_t", "i"}};
    profile.body = {
        Code::line("@path@ = std::getenv(\"WOLVRIX_GRHSIM_SN_PROFILE\");"),
        Code::block("if (@path@)", {Code::line("@out@ = std::fopen(@path@, \"w\");"), Code::line("if (!@out@) throw std::runtime_error(\"cannot open WOLVRIX_GRHSIM_SN_PROFILE\");")}),
        Code::line("std::fprintf(@out@, \"supernode_id\\tphase\\tfires\\t\" GRHSIM_PROFILE_UNIT \"\\n\");"),
        Code::block("for (@i@ = 0; @i@ < snTimeFires_.size(); ++@i@)", {
            Code::block("if (snTimeFires_[@i@])", {
                Code::line("std::fprintf(@out@, \"%llu\\tCompute\\t%llu\\t%llu\\n\", static_cast<unsigned long long>(@i@), static_cast<unsigned long long>(snTimeFires_[@i@]), static_cast<unsigned long long>(snTimeTicks_[@i@]));")
            })
        }), Code::line("if (@out@ != stderr) std::fclose(@out@);"), Code::line("if (@out@ == stderr) std::fflush(@out@);"),
        Code::line("if (computeActivityEnabled_) dump_compute_activity();")
    };
    profile.body = {Code::block("if constexpr (WOLVRIX_GRHSIM_SN_TIMING)", std::move(profile.body))};
    addFunction(std::move(profile), true);
    Function configureDefault{"configure_waveform", "bool enabled"};
    configureDefault.body = {Code::line("configure_waveform(enabled, \"grhsim.fst\");")}; addFunction(std::move(configureDefault), true);
    Function configure{"configure_waveform", "bool enabled, const char *path"};
    if (waveform_) configure.body = {
        Code::line("if (waveform_ctx_) fstWriterClose(waveform_ctx_);"), Code::line("waveform_ctx_ = nullptr;"),
        Code::line("waveform_entries_.clear();"), Code::line("waveform_path_ = path ? path : \"grhsim.fst\";"),
        Code::line("waveform_enabled_ = enabled;")
    };
    else configure.body = {Code::line("(void)path;"), Code::line("if (enabled) throw std::runtime_error(\"waveform was not enabled at emit time\");")};
    addFunction(std::move(configure), true);
    Function waveformEnabled{"waveform_enabled", "", "bool", true};
    waveformEnabled.body = {Code::line(std::string("return ") + (waveform_ ? "waveform_enabled_;" : "false;"), true)}; addFunction(std::move(waveformEnabled), true);
    if (!waveform_) return;
#if !WOLVRIX_HAVE_LIBFST
    throw std::invalid_argument("waveform emit requires the configured libfst support");
#endif
    Function destructor{"~" + class_, "", ""};
    destructor.body = {Code::line("if (waveform_ctx_) fstWriterClose(waveform_ctx_);")}; addFunction(std::move(destructor), true);
    Function registerSignal{"wave_register", "const char *name, const void *data, std::size_t bytes, std::uint32_t width, bool real"};
    registerSignal.locals = {{"const char*", "name", "{}", true}, {"const void*", "data", "{}", true}, {"std::size_t", "bytes", "{}", true},
        {"std::uint32_t", "width", "{}", true}, {"bool", "real", "{}", true}, {"fstHandle", "handle"}};
    registerSignal.body = {
        Code::line("@handle@ = fstWriterCreateVar(waveform_ctx_, @real@ ? FST_VT_VCD_REAL : FST_VT_SV_LOGIC, FST_VD_IMPLICIT, @width@, @name@, 0);"),
        Code::line("waveform_entries_.push_back(WaveEntry{@data@, @bytes@, @width@, @real@, @handle@, std::vector<unsigned char>(@bytes@), false});")
    }; addFunction(std::move(registerSignal));
    Function setup{"ensure_waveform_open"};
    inFunction(setup, {}, [&](auto& code) {
        std::vector<Code> open{
            Code::line("waveform_ctx_ = fstWriterCreate(waveform_path_.c_str(), 1);"),
            Code::line("if (!waveform_ctx_) throw std::runtime_error(\"cannot open FST waveform\");"),
            Code::line("fstWriterSetPackType(waveform_ctx_, FST_WR_PT_ZLIB);"),
            Code::line("fstWriterSetFileType(waveform_ctx_, FST_FT_VERILOG);"),
            Code::line("fstWriterSetTimescale(waveform_ctx_, -9);"),
            Code::line("fstWriterSetVersion(waveform_ctx_, \"wolvrix grhsim-cpu-st-cpp\");"),
            Code::line("fstWriterSetScope(waveform_ctx_, FST_ST_VCD_MODULE, " + quote(graph_.symbol()) + ", nullptr);")
        };
        for (const auto symbol : graph_.declaredSymbols()) {
            const auto text = std::string(graph_.symbolText(symbol));
            if (!options_.traceUnderscoreValues && !text.empty() && text.front() == '_') continue;
            std::string source; LogicalType type;
            if (const auto state = graph_.findOperation(symbol); state && (graph_.opKind(state) == ::wolvrix::lib::dialect::grh::op::registerDecl || graph_.opKind(state) == ::wolvrix::lib::dialect::grh::op::latch)) {
                type = dialect::grh::stateLogicalType(graph_, state); source = stateRef(state);
            } else if (const auto value = graph_.findValue(symbol); value &&
                       (directStates_.contains(value) || storage_.contains(value))) {
                type = graph_.valueLogicalType(value); source = read(value);
            } else continue;
            if (type.kind == core::ValueType::String) continue;
            const auto element = leafType(type);
            const auto hostWidth = element.kind == core::ValueType::Real ? 64 : element.width <= 8 ? 8 : element.width <= 16 ? 16 : element.width <= 32 ? 32 : (element.width + 63) / 64 * 64;
            const auto rows = type.kind == core::ValueType::Logic ? type.width / element.width : 1;
            if (rows * hostWidth / 8 > 512) continue;
            for (int64_t i = 0; i < rows; ++i) {
                const auto cell = type.shape.empty() ? source : row(source, type.shape, std::to_string(i));
                std::string label = text;
                int64_t stride = rows;
                for (const auto size : type.shape) { stride /= size; label += '[' + std::to_string((i / stride) % size) + ']'; }
                open.push_back(Code::line("wave_register(" + quote(label) + ", &" + cell + ", sizeof(" + cell + "), " +
                    std::to_string(element.kind == core::ValueType::Real ? 64 : element.width) + ", " + (element.kind == core::ValueType::Real ? "true" : "false") + ");"));
            }
        }
        open.push_back(Code::line("fstWriterSetUpscope(waveform_ctx_);"));
        code.push_back(Code::block("if (waveform_enabled_ && !waveform_ctx_)", std::move(open)));
    }); addFunction(std::move(setup));
    Function trace{"dump_waveform"};
    trace.locals = {{"std::size_t", "i"}, {"WaveEntry*", "entry"}, {"std::uint64_t", "scalar"}};
    trace.body = {
        Code::line("ensure_waveform_open();"),
        Code::block("if (waveform_ctx_)", {
            Code::line("fstWriterEmitTimeChange(waveform_ctx_, waveform_time_++);"),
            Code::block("for (@i@ = 0; @i@ < waveform_entries_.size(); ++@i@)", {
                Code::line("@entry@ = &waveform_entries_[@i@];"),
                Code::block("if (!@entry@->valid || std::memcmp(@entry@->previous.data(), @entry@->data, @entry@->bytes) != 0)", {
                    Code::block("if (@entry@->real)", {Code::line("fstWriterEmitValueChange(waveform_ctx_, @entry@->handle, @entry@->data);")}),
                    Code::block("if (!@entry@->real && @entry@->width <= 64)", {
                        Code::line("@scalar@ = 0;"), Code::line("std::memcpy(&@scalar@, @entry@->data, @entry@->bytes);"),
                        Code::line("fstWriterEmitValueChange64(waveform_ctx_, @entry@->handle, @entry@->width, @scalar@);")
                    }),
                    Code::block("if (!@entry@->real && @entry@->width > 64)", {
                        Code::line("fstWriterEmitValueChangeVec64(waveform_ctx_, @entry@->handle, @entry@->width, static_cast<const std::uint64_t*>(@entry@->data));")
                    }),
                    Code::line("std::memcpy(@entry@->previous.data(), @entry@->data, @entry@->bytes);"),
                    Code::line("@entry@->valid = true;")
                })
            })
        })
    }; addFunction(std::move(trace));
}

std::string CpuStEmitContext::counterBinding(const std::filesystem::path& staging) const {
    uint64_t hash = 14695981039346656037ull;
    const auto append = [&](std::string_view text) {
        for (const unsigned char ch : text) { hash ^= ch; hash *= 1099511628211ull; }
    };
    append(counterSnapshot_);
    for (const auto& site : counterSites_)
        for (const auto& text : {std::string(graph_.getOperation(site.operation).symbolText()), site.category, site.function}) {
            append(std::to_string(text.size())); append(":"); append(text);
        }
    for (const auto& name : counterBindingFiles_) {
        append(std::to_string(name.size())); append(":"); append(name);
        append(std::to_string(std::filesystem::file_size(staging / name))); append(":");
        std::ifstream input(staging / name, std::ios::binary);
        input.exceptions(std::ios::badbit);
        if (!input) throw std::runtime_error("Cannot read execution binding source: " + name);
        char buffer[65536];
        while (input.read(buffer, sizeof(buffer)) || input.gcount())
            append(std::string_view(buffer, static_cast<std::size_t>(input.gcount())));
    }
    return std::to_string(hash);
}

std::string CpuStEmitContext::counterMetadata() const {
    slang::JsonWriter json;
    json.startObject();
    json.writeProperty("schema"); json.writeValue(std::string_view("grhsim-execution-counts.v1"));
    json.writeProperty("graph_file"); json.writeValue(std::string_view("execution-counter-graph.json"));
    json.writeProperty("binding_fnv1a64"); json.writeValue(counterBinding_);
    json.writeProperty("binding_files"); json.startArray();
    for (const auto& file : counterBindingFiles_) json.writeValue(file);
    json.endArray();
    json.writeProperty("sites"); json.startArray();
    for (const auto& site : counterSites_) {
        json.startObject();
        json.writeProperty("operation"); json.writeValue(graph_.getOperation(site.operation).symbolText());
        json.writeProperty("category"); json.writeValue(site.category);
        json.writeProperty("function"); json.writeValue(site.function);
        json.endObject();
    }
    json.endArray();
    json.writeProperty("elided_operations"); json.startArray();
    for (const auto op : graph_.operations())
        if ((identityElisions_.contains(op) || leafElisions_.contains(op) || (graph_.opKind(op) == ::wolvrix::lib::dialect::grh::op::assign && graph_.opResults(op).size() == 1 &&
            viewOnly_.at(graph_.opResults(op)[0]))) && ::wolvrix::lib::core::readAttribute<Key>(graph_, op, sim::kPartition))
            json.writeValue(graph_.getOperation(op).symbolText());
    json.endArray(); json.endObject();
    return std::string(json.view());
}

void CpuStEmitContext::codeMap(std::ostream& output, const std::vector<WrittenFunctions>& written,
                               const std::map<std::string, std::string>& sources) const {
    StreamingJsonWriter json(output);
    const auto text = [&](std::string_view key, std::string_view value) { json.writeProperty(key); json.writeValue(value); };
    const auto strings = [&](std::string_view key, const auto& values) {
        json.writeProperty(key); json.startArray();
        for (const auto& value : values) json.writeValue(std::string_view(value));
        json.endArray();
    };
    const auto location = [&](const std::optional<core::SrcLoc>& loc) {
        json.writeProperty("source_location"); json.startObject();
        if (loc) {
            text("file", loc->file);
            json.writeProperty("line"); json.writeValue(uint64_t(loc->line));
            json.writeProperty("column"); json.writeValue(uint64_t(loc->column));
            json.writeProperty("end_line"); json.writeValue(uint64_t(loc->endLine));
            json.writeProperty("end_column"); json.writeValue(uint64_t(loc->endColumn));
            text("origin", loc->origin); text("pass", loc->pass); text("note", loc->note);
        }
        json.endObject();
    };
    const auto owner = [&](OperationId op) {
        strings("logical_partition", ::wolvrix::lib::core::readAttribute<Key>(graph_, op, sim::kPartition).value_or(Key{}));
        strings("execution_owner", executionOwner(op));
    };
    const auto reference = [&](std::string_view role, const std::string& ref) {
        json.startObject(); text("role", role); text("reference", ref); json.endObject();
    };
    json.startObject();
    text("schema", "grhsim-code-map.v1"); text("top", graph_.symbol());
    text("identity_scope", "op/value IDs identify this frozen graph only; full symbols and origin sets are in grhsim.txt");
    json.writeProperty("readable_names"); json.writeValue(true);
    std::map<std::vector<std::string>, std::size_t> originSets;
    for (const auto op : graph_.operations()) {
        const auto origins = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "originModules").value_or(std::vector<std::string>{});
        if (!originSets.contains(origins)) originSets.emplace(origins, originSets.size());
    }
    json.writeProperty("origin_sets"); json.startArray();
    for (const auto& [origins, id] : originSets) {
        json.startObject(); json.writeProperty("id"); json.writeValue(uint64_t(id)); strings("modules", origins); json.endObject();
    }
    json.endArray();
    json.writeProperty("values"); json.startArray();
    for (const auto value : graph_.values()) {
        json.startObject(); text("value_id", "v" + std::to_string(value.index)); text("cpp_name", valueName(value));
        text("packed_prefix", packedPrefix(value));
        text("symbol", graph_.symbolText(graph_.valueSymbol(value)));
        text("cpp_type", cppType(graph_.valueLogicalType(value)));
        json.writeProperty("generation"); json.writeValue(uint64_t(value.generation));
        const auto producer = graph_.valueDef(value);
        if (producer) text("producer", "o" + std::to_string(producer.index));
        location(graph_.valueSrcLoc(value));
        json.writeProperty("storage"); json.startArray();
        if (const auto found = storage_.find(value); found != storage_.end()) reference("primary", found->second);
        if (const auto found = directStates_.find(value); found != directStates_.end())
            reference("committed-state", stateRef(found->second));
        if (const auto found = snapshotViews_.find(value); found != snapshotViews_.end()) {
            auto source = found->second;
            while (snapshotViews_.contains(source)) source = snapshotViews_.at(source);
            reference("snapshot-view", storage_.at(source));
        }
        json.endArray();
        if (const auto found = snapshotViews_.find(value); found != snapshotViews_.end())
            text("snapshot_source", "v" + std::to_string(found->second.index));
        json.endObject();
    }
    json.endArray();
    json.writeProperty("operations"); json.startArray();
    for (const auto op : graph_.operations()) {
        json.startObject(); text("operation_id", "o" + std::to_string(op.index)); text("cpp_name", name(op));
        text("symbol", graph_.symbolText(graph_.operationSymbol(op))); text("kind", core::toString(graph_.opKind(op)));
        json.writeProperty("generation"); json.writeValue(uint64_t(op.generation));
        json.writeProperty("origin_set"); json.writeValue(uint64_t(originSets.at(
            ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph_, op, "originModules").value_or(std::vector<std::string>{}))));
        json.writeProperty("operands"); json.startArray();
        for (const auto arg : graph_.opOperands(op)) json.writeValue("v" + std::to_string(arg.index));
        json.endArray();
        json.writeProperty("results"); json.startArray();
        for (const auto result : graph_.opResults(op)) json.writeValue("v" + std::to_string(result.index));
        json.endArray();
        location(graph_.opSrcLoc(op)); owner(op);
        const bool elided = identityElisions_.contains(op) || leafElisions_.contains(op) ||
            (graph_.opKind(op) == ::wolvrix::lib::dialect::grh::op::assign && graph_.opResults(op).size() == 1 && viewOnly_.at(graph_.opResults(op)[0]));
        json.writeProperty("elided"); json.writeValue(elided);
        const auto kind = graph_.opKind(op);
        if (kind == dialect::grh::op::registerDecl || kind == dialect::grh::op::latch)
            text("state_reference", stateRef(op));
        if (const auto bit = writerEnableOrdinal_.find(op); bit != writerEnableOrdinal_.end()) {
            json.writeProperty("enable_bit"); json.writeValue(uint64_t(bit->second));
        }
        json.writeProperty("storage"); json.startArray();
        for (const auto& [store, layout] : fieldLayouts_)
            if (layout.references.contains(name(op))) reference(store, fieldRef(store, name(op)));
        json.endArray();
        json.endObject();
    }
    json.endArray();
    json.writeProperty("stores"); json.startArray();
    for (const auto& [store, fields] : fields_) {
        json.startObject(); text("name", store); text("type", store + "Type");
        json.writeProperty("fields"); json.startArray();
        if (const auto found = fields_.find(store); found != fields_.end()) for (const auto& field : found->second) {
            json.startObject(); text("name", field.name); text("type", field.type);
            text("reference", fieldRef(store, field.name)); json.endObject();
        }
        json.endArray(); json.endObject();
    }
    json.endArray();
    json.writeProperty("functions"); json.startArray();
    for (std::size_t i = 0; i < written.size(); ++i) for (const auto& function : written[i].functions) {
        json.startObject(); text("name", function.name); text("source", sources.at(function.name));
        text("root_function", functionNames_[i]); strings("operations", function.operations);
        json.writeProperty("locals"); json.startArray();
        for (const auto& [name, reference] : function.localReferences) {
            json.startObject(); text("name", name); text("reference", reference);
            text("type", function.localTypes.at(name)); json.endObject();
        }
        json.endArray(); json.endObject();
    }
    json.endArray();
    json.writeProperty("compute_functions"); json.startArray();
    for (std::size_t i = 0; i < computeOwners_.size(); ++i) {
        json.startObject(); text("name", computeFunctionNames_[i]);
        json.writeProperty("ordinal"); json.writeValue(uint64_t(i));
        strings("execution_owner", computeOwners_[i]); json.endObject();
    }
    json.endArray(); json.endObject();
    output.put('\n');
}

std::string CpuStEmitContext::commitStats() const {
    std::size_t writerCount = 0;
    if (singleClock_) {
        for (const auto op : graph_.operations()) writerCount += dialect::grhsim::isWriter(graph_.opKind(op));
    } else for (const auto& block : schedule_.blocks) writerCount += block.writers.size();
    std::ostringstream out;
    out << "{\n  \"graph\": " << quote(graph_.symbol())
        << ",\n  \"commit_blocks\": " << schedule_.blocks.size()
        << ",\n  \"writers\": " << writerCount
        << ",\n  \"bitmapped_writers\": " << writerEnableOrdinal_.size()
        << ",\n  \"enable_word_probes\": " << commitEnableSegments_
        << ",\n  \"shadow_partitions\": " << shadowCount_
        << ",\n  \"shadow_dirty_words\": " << shadowWordMasks_.size()
        << ",\n  \"shared_enable_groups\": " << commitSharedEnableGroups_
        << ",\n  \"shadow_operand_change_sources\": " << std::count_if(shadowFanout_.begin(), shadowFanout_.end(),
            [](const auto& entry) { return !entry.second.empty(); })
        << ",\n  \"publication_aggregation_groups\": " << publicationAggregationGroups_
        << ",\n  \"publication_aggregation_sites\": " << publicationAggregationSites_;
    if (singleClock_) out << ",\n  \"next_states\": " << nextStates_.size()
                         << ",\n  \"next_active_bytes\": " << (computeOwners_.size() + 7) / 8;
    if (compactNextArrays_) out << ",\n  \"in_place_next_arrays\": " << inPlaceNextArrays_.size()
                                << ",\n  \"row_tracked_next_arrays\": " << rowNextStates_.size()
                                << ",\n  \"whole_write_next_arrays\": " << wholeWriteNextArrays_
                                << ",\n  \"direct_small_array_muxes\": " << directArrayMuxes_;
    if (smallNextArrayBytes_) out << ",\n  \"small_next_array_bytes\": " << smallNextArrayBytes_
                                  << ",\n  \"grouped_array_next_states\": " << smallNextArrays_.size();
    if (bitmapNextArrayRows_) out << ",\n  \"bitmap_next_array_states\": " << bitmapNextArrays_.size()
                                  << ",\n  \"constant_array_row_marks\": " << constantArrayRowMarks_;
    if (groupScalarNext_) out << ",\n  \"scalar_next_groups\": " << scalarNextGroups_.size()
                             << ",\n  \"grouped_scalar_next_states\": "
                             << scalarNextSlots_.size() - smallNextArrays_.size() - bitmapNextArrays_.size();
    if (!sparseCommitWords_.empty()) {
        out << ",\n  \"sparse_commit_words\": [";
        for (std::size_t i = 0; i < emittedSparseCommitWords_.size(); ++i) {
            if (i) out << ", ";
            out << emittedSparseCommitWords_[i];
        }
        out << "]";
    }
    if (splitSiblingMarking_)
        out << ",\n  \"split_sibling_states\": " << splitSiblingWords_.size() - unrolledSiblingStates_;
    if (unrollSiblingMarking_)
        out << ",\n  \"unrolled_sibling_states\": " << unrolledSiblingStates_;
    if (restoreConsumedSiblingBit_)
        out << ",\n  \"restored_sibling_states\": " << restoredSiblingStates_;
    if (preciseScalarShadows_)
        out << ",\n  \"precise_scalar_shadows\": " << preciseScalarShadowCount_;
    if (hoistCommitWordEnable_)
        out << ",\n  \"hoisted_commit_word_enables\": " << hoistedCommitWordEnables_
            << ",\n  \"hoisted_commit_subword_enables\": " << hoistedCommitSubwordEnables_;
    if (groupCommitEvents_)
        out << ",\n  \"merged_commit_event_checks\": " << groupedCommitEventGuards_;
    out << "\n}\n";
    return out.str();
}

std::string CpuStEmitContext::activationStats() const {
    uint64_t valueEdges = 0, inputEdges = 0, constantEdges = 0, computeEdges = 0, pulseEdges = 0;
    uint64_t stateChangeEdges = 0, stateWriteEdges = 0;
    std::set<std::pair<std::size_t, std::size_t>> computePairs;
    for (const auto value : changePublications_) {
        const auto& targets = fanout_.at(value);
        valueEdges += targets.size();
        const auto producer = graph_.valueDef(value);
        if (!producer) inputEdges += targets.size();
        else {
            if (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::constant) constantEdges += targets.size();
            const auto& source = executionOwner(producer);
            if (ordinal_.contains(source)) {
                computeEdges += targets.size();
                for (const auto target : targets) computePairs.emplace(ordinal_.at(source), target);
            }
        }
    }
    for (const auto value : pulsePublications_) pulseEdges += eventSubscribers_.at(value).size();
    for (const auto state : statePublications_) {
        const auto found = stateFanout_.find(state);
        if (found == stateFanout_.end()) continue;
        if (!dialect::grh::stateLogicalType(graph_, state).shape.empty()) stateWriteEdges += found->second.size();
        else stateChangeEdges += found->second.size();
    }
    std::ostringstream out;
    out << "{\n  \"schema\": \"grhsim-activation-stats.v1\",\n  \"graph\": " << quote(graph_.symbol())
        << ",\n  \"compute_supernodes\": " << computeOwners_.size()
        << ",\n  \"compute_data_dag_edges\": " << computeDataEdges_
        << ",\n  \"compute_dependency_dag_edges\": " << computeDependencyEdges_
        << ",\n  \"value_change_activation_edges\": " << valueEdges
        << ",\n  \"input_change_activation_edges\": " << inputEdges
        << ",\n  \"constant_change_activation_edges\": " << constantEdges
        << ",\n  \"compute_compute_change_activation_edges\": " << computeEdges
        << ",\n  \"unique_compute_compute_change_activation_edges\": " << computePairs.size()
        << ",\n  \"event_pulse_activation_edges\": " << pulseEdges
        << ",\n  \"event_effect_owners\": " << computeEffectFireOwners_
        << ",\n  \"additional_effect_fire_activation_edges\": " << computeEffectFireEdges_
        << ",\n  \"state_change_activation_edges\": " << stateChangeEdges
        << ",\n  \"state_write_activation_edges\": " << stateWriteEdges
        << ",\n  \"total_activation_edges\": " << valueEdges + pulseEdges + stateChangeEdges + stateWriteEdges
        << ",\n  \"value_change_sources\": " << changePublications_.size()
        << ",\n  \"event_pulse_sources\": " << pulsePublications_.size()
        << ",\n  \"state_publication_sources\": " << statePublications_.size();
    if (sparseComputeByteCount_) out << ",\n  \"sparse_compute_bytes\": " << sparseComputeByteCount_;
    if (sparseComputeWords_) out << ",\n  \"sparse_compute_words\": " << sparseComputeWordCount_;
    if (guardedComputeBatchCount_) out << ",\n  \"guarded_compute_batches\": " << guardedComputeBatchCount_;
    if (compactComputeDispatch_)
        out << ",\n  \"compute_inline_max_lines\": " << computeInlineMaxLines_
            << ",\n  \"inlined_tiny_compute_nodes\": " << inlinedTinyComputeNodes_
            << ",\n  \"colocated_compute_batches\": " << colocatedComputeBatches_;
    if (guardedInlineComputeWordCount_) out << ",\n  \"guarded_inline_compute_words\": " << guardedInlineComputeWordCount_;
    if (prioritizeArrayWriters_)
        out << ",\n  \"array_writer_groups\": " << arrayWriterGroups_
            << ",\n  \"grouped_array_writers\": " << groupedArrayWriters_
            << ",\n  \"guarded_array_writer_operations\": " << guardedArrayWriterOperations_
            << ",\n  \"aligned_array_writer_groups\": " << alignedArrayWriterGroups_;
    out << "\n}\n";
    return out.str();
}

std::vector<std::string> CpuStEmitContext::generate(const std::filesystem::path& staging) {
    phase("generate-start");
    // Consume each source function as it is built. The large structured bodies
    // and rendered definitions never accumulate alongside the whole model.
    struct Definition { std::uint64_t bytes; };
    std::vector<Definition> definitions;
    std::vector<WrittenFunctions> written;
    const auto bodyPath = staging / ".function-bodies";
    std::ofstream bodies(bodyPath, std::ios::binary);
    bodies.exceptions(std::ios::badbit | std::ios::failbit);
    writeFunction_ = [&](Function function) {
        if (timing_.enabled()) {
            const auto count = [&](auto&& self, const std::vector<Code>& code) -> std::size_t {
                std::size_t nodes = code.size();
                for (const auto& statement : code)
                    nodes += self(self, statement.body) + self(self, statement.alternative);
                return nodes;
            };
            codeNodes_ += count(count, function.body);
            if (functionNames_.size() <= 4) phase("function-write-start");
        }
        const auto maxLines = function.splitByLineBudget ? maxLines_ : std::numeric_limits<std::size_t>::max();
        auto group = writeFunction(std::move(function), class_, maxLines);
        for (auto& emitted : group.functions) {
            definitions.push_back({emitted.definition.size()});
            if (timing_.enabled()) { ++writtenFunctions_; writtenBytes_ += emitted.definition.size(); }
            bodies << emitted.definition;
            std::string().swap(emitted.definition);
        }
        written.push_back(std::move(group));
        if (timing_.enabled() && (functionNames_.size() <= 4 || functionNames_.size() % 4096 == 0))
            phase("function-write-progress");
    };
    analyze();
    buildConstantSources();
    phase("constant-source-functions");
    buildPhases();
    buildInit();
    phase("init-functions");
    for (auto& [store, layout] : fieldLayouts_) std::vector<Local>().swap(layout.physicalFields);
    buildRuntime();
    phase("runtime-functions");
    buildObservers();
    phase("observer-functions");
    writeFunction_ = {};
    bodies.close();
    std::vector<std::string> files;
    const auto finished = [&](const std::string& path) {
        if (std::filesystem::file_size(staging / path) > options_.maxOutputFileBytes)
            throw std::invalid_argument("Generated artifact exceeds maxOutputFileBytes: " + path);
        files.push_back(path);
    };
    const auto save = [&](const std::string& path, std::string_view contents) {
        std::ofstream output(staging / path, std::ios::binary);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << contents; output.close(); finished(path);
    };
    std::ofstream header(staging / (prefix_ + ".hpp"), std::ios::binary);
    header.exceptions(std::ios::badbit | std::ios::failbit);
    header << "#pragma once\n#include <algorithm>\n#include <array>\n#include <chrono>\n#include <cctype>\n#include <cstdint>\n#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n#include <functional>\n#include <initializer_list>\n#include <iostream>\n#include <map>\n#include <span>\n#include <sstream>\n#include <stdexcept>\n#include <string>\n#include <string_view>\n#include <vector>\n";
    header << "#include <bit>\n#include <utility>\n";
    if (waveform_) header << "#include \"fstapi.h\"\n";
    header << "#if !defined(__clang__) || !defined(__BITINT_MAXWIDTH__)\n#error \"grhsim CPU requires clang with unsigned _BitInt support\"\n#endif\n"
        << "#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__\n#error \"grhsim CPU requires little-endian word storage\"\n#endif\n"
        << "#ifndef WOLVRIX_GRHSIM_SN_TIMING\n#define WOLVRIX_GRHSIM_SN_TIMING 0\n#endif\n"
        << "#ifndef WOLVRIX_GRHSIM_PERF\n#define WOLVRIX_GRHSIM_PERF 0\n#endif\n"
        << "#if WOLVRIX_GRHSIM_PERF\n#define GRHSIM_PERF_COUNT(field) (++perf_.field)\n#else\n#define GRHSIM_PERF_COUNT(field) ((void)0)\n#endif\n"
        << "#if defined(__x86_64__)\n#include <x86intrin.h>\n#define GRHSIM_PROFILE_CLOCK(aux) __rdtscp(&(aux))\n#define GRHSIM_PROFILE_UNIT \"cycles\"\n"
        << "#else\n#define GRHSIM_PROFILE_CLOCK(aux) static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count())\n#define GRHSIM_PROFILE_UNIT \"nanoseconds\"\n#endif\n"
        << "static_assert(sizeof(unsigned _BitInt(65)) == 16 && alignof(unsigned _BitInt(65)) == 8);\n"
        << "class " << class_ << " {\npublic:\n";
    std::set<std::string> memberNames{class_, "PerfCounters", "TaskArg", "compute_partition_pending_bits", "perf_", "profileEnabled_", "snTimeTicks_", "snTimeFires_", "numeric_select"};
    memberNames.insert({"computeActivityEnabled_", "computeActivityBins_", "computeActivitySteps_",
                        "record_compute_byte", "dump_compute_activity"});
    if (sparseComputeWordCount_) memberNames.insert({"take_compute_pending_word", "record_compute_word_byte"});
    if (singleClock_)
        memberNames.insert({"next_active_bits", "pending_next_copies_", "pending_next_copy_count_", "compute_interrupted_"});
    if (rowNextStates_.size() != bitmapNextArrays_.size()) memberNames.insert("PendingArrayRows");
    if (!bitmapNextArrays_.empty()) memberNames.insert("PendingArrayBitmap");
    if (!scalarNextGroups_.empty())
        memberNames.insert({"scalar_next_dirty_", "scalar_next_word_pending", "activate_next_word"});
    if (!startupResetWrites_.empty()) memberNames.insert("first_step_");
    const auto activeWords = (computeOwners_.size() + 7) / 8;
    const bool emitsPendingWord = (!inlineSupernodes_ && activeWords >= 8) || guardedInlineComputeWordCount_ != 0;
    if (emitsPendingWord) memberNames.insert("compute_pending_word");
    if (!writerEnableOrdinal_.empty()) memberNames.insert("writer_enable_words");
    if (!commitStateSamples_.empty()) memberNames.insert("commit_state_sample_dirty_bits");
    if (!shadowWordMasks_.empty()) {
        memberNames.insert("commit_shadow_dirty_bits");
        memberNames.insert("commit_shadows_pending");
        memberNames.insert("mark_commit_siblings");
        memberNames.insert("ShadowWordMask");
    }
    if (!deferredTasks_.empty()) memberNames.insert("OutputTask");
    if (!counterSnapshot_.empty()) { memberNames.insert("opExecCounts_"); memberNames.insert("opExecEvals_"); }
    for (const auto& [store, fields] : fields_) memberNames.insert(store);
    for (const auto& name : functionNames_) memberNames.insert(name);
    const auto port = [&](const core::Port& port) {
        const auto name = identifier(port.name);
        if (!memberNames.insert(name).second) throw std::invalid_argument("CPU port collides with a generated member: " + name);
        header << "    " << cppType(graph_.valueLogicalType(port.value)) << ' ' << name << "{};\n";
    };
    for (const auto& input : inputs_) port(input);
    for (const auto& output : outputs_) port(output);
    header << "    " << class_ << "() = default;\n"
        << "    " << class_ << "(const " << class_ << "&) = delete;\n"
        << "    " << class_ << "& operator=(const " << class_ << "&) = delete;\n"
        << "    struct PerfCounters {\n        std::uint64_t evalCount=0, round1Count=0, round2Count=0, totalRoundCount=0, computeBatchExecCount=0, commitBatchExecCount=0, touchedScalarStateCount=0, touchedWriteCount=0, commitEnableWordSkips=0, commitShadowExecCount=0;\n    };\n";
    for (std::size_t i = 0; i < functionNames_.size(); ++i) if (publicFunctions_.contains(functionNames_[i])) header << written[i].functions[0].declaration;
    header << "private:\n";
    if (rowNextStates_.size() != bitmapNextArrays_.size()) header << R"CPP(
    template<std::size_t RowCount, class Index, bool TrackRows, bool TrackFull> struct PendingArrayRows {
        std::array<std::uint64_t, TrackRows ? (RowCount + 63) / 64 : 0> dirty{};
        std::array<Index, TrackRows ? RowCount : 0> rows;
        std::size_t count = 0;
        bool full_dirty = false;

        bool pending() const noexcept {
            return (TrackFull && full_dirty) || count != 0;
        }

        bool mark_row(std::size_t row) noexcept {
            static_assert(TrackRows);
            if constexpr (TrackFull) {
                if (full_dirty) return false;
            }
            const auto mask = UINT64_C(1) << (row % 64);
            auto& bits = dirty[row / 64];
            if (bits & mask) return false;
            bits |= mask;
            const bool first = count == 0;
            rows[count++] = static_cast<Index>(row);
            return first;
        }

        bool mark_full() noexcept {
            static_assert(TrackFull);
            const bool first = !pending();
            full_dirty = true;
            return first;
        }

        template<class Row>
        void commit(std::array<Row, RowCount>& current, const std::array<Row, RowCount>& next) noexcept {
            if constexpr (TrackFull) {
                if (full_dirty) {
                    current = next;
                    if constexpr (TrackRows) dirty.fill(0);
                    count = 0;
                    full_dirty = false;
                    return;
                }
            }
            if constexpr (TrackRows) {
                for (std::size_t i = 0; i < count; ++i) {
                    const std::size_t row = rows[i];
                    current[row] = next[row];
                    dirty[row / 64] = 0;
                }
                count = 0;
            }
        }

        void clear() noexcept {
            dirty.fill(0);
            count = 0;
            full_dirty = false;
        }
    };
)CPP";
    if (!bitmapNextArrays_.empty()) header << R"CPP(
    template<std::size_t RowCount, bool TrackFull> struct PendingArrayBitmap {
        std::array<std::uint64_t, (RowCount + 63) / 64> dirty{};
        bool full_dirty = false;

        void mark_row(std::size_t row) noexcept {
            dirty[row / 64] |= UINT64_C(1) << (row % 64);
        }

        template<class Row>
        void commit(std::array<Row, RowCount>& current, const std::array<Row, RowCount>& next) noexcept {
            if constexpr (TrackFull) {
                if (full_dirty) {
                    current = next;
                    clear();
                    return;
                }
            }
            for (std::size_t word = 0; word < dirty.size(); ++word) {
                auto bits = dirty[word];
                while (bits) {
                    const auto row = word * 64 + std::countr_zero(bits);
                    current[row] = next[row];
                    bits &= bits - 1;
                }
                dirty[word] = 0;
            }
        }

        void clear() noexcept {
            dirty.fill(0);
            full_dirty = false;
        }
    };
)CPP";
    if (!startupResetWrites_.empty()) header << "    bool first_step_ = true;\n";
    if (singleClock_)
        header << "    std::array<void (" << class_ << "::*)(),"
               << nextStates_.size() - scalarNextSlots_.size() - inPlaceNextArrays_.size() +
                    std::ranges::count_if(splitNextStates_, [&](const auto state) {
                        return !scalarNextSlots_.contains(state) && !inPlaceNextArrays_.contains(state) &&
                            !rowNextStates_.contains(state);
                    })
               << "> pending_next_copies_;\n"
               << "    std::size_t pending_next_copy_count_ = 0;\n"
               << "    bool compute_interrupted_ = false;\n"
               << "    std::array<std::uint8_t," << activeWords << "> next_active_bits{};\n";
    if (!scalarNextGroups_.empty())
        header << "    std::array<std::uint8_t," << scalarNextGroups_.size() << "> scalar_next_dirty_{};\n"
            << "    bool scalar_next_word_pending(std::size_t first) const noexcept {\n"
            << "        std::uint64_t pending;\n"
            << "        std::memcpy(&pending, scalar_next_dirty_.data() + first, sizeof(pending));\n"
            << "        return pending != 0;\n"
            << "    }\n"
            << "    template<class T> void activate_next_word(std::size_t first, T mask) noexcept {\n"
            << "        T pending;\n"
            << "        std::memcpy(&pending, next_active_bits.data() + first, sizeof(pending));\n"
            << "        pending |= mask;\n"
            << "        std::memcpy(next_active_bits.data() + first, &pending, sizeof(pending));\n"
            << "    }\n";
    // Both scalar operands are already available under the consumer's guard.
    // Passing them by value avoids conditional loads in numeric mux chains.
    header << "    template<class T> static T numeric_select(bool condition, T yes, T no) noexcept {\n"
        << "        return __builtin_unpredictable(condition) ? yes : no;\n    }\n";
    header << "    struct TaskArg { char kind; const void *data; std::size_t bytes; std::size_t width; bool isSigned; };\n";
    if (!deferredTasks_.empty()) header << "    using OutputTask = void (" << class_ << "::*)();\n";
    for (auto& [store, layout] : fieldLayouts_) {
        header << layout.declaration;
        std::string().swap(layout.declaration);
        header << "    " << store << "Type " << store << "{};\n";
    }
    header << "    std::array<std::uint8_t," << activeWords << "> compute_partition_pending_bits{};\n";
    if (emitsPendingWord)
        header << "    bool compute_pending_word(std::size_t first) const noexcept {\n"
            << "        std::uint64_t pending;\n"
            << "        std::memcpy(&pending, compute_partition_pending_bits.data() + first, sizeof(pending));\n"
            << "        return pending != 0;\n"
            << "    }\n";
    if (sparseComputeWordCount_) header << R"CPP(
    std::uint64_t take_compute_pending_word(std::size_t first) noexcept {
        std::uint64_t pending;
        auto* bytes = compute_partition_pending_bits.data() + first;
        std::memcpy(&pending, bytes, sizeof(pending));
        std::memset(bytes, 0, sizeof(pending));
        return pending;
    }

    void record_compute_word_byte(std::uint64_t pending, unsigned bit, unsigned& previous_byte) noexcept {
        const auto byte = bit / 8;
        if (byte == previous_byte) return;
        previous_byte = byte;
        record_compute_byte(static_cast<std::uint8_t>(pending >> (byte * 8)));
    }
)CPP";
    if (!writerEnableOrdinal_.empty())
        header << "    std::array<std::uint64_t," << (writerEnableOrdinal_.size() + 63) / 64 << "> writer_enable_words{};\n";
    if (!commitStateSamples_.empty())
        header << "    std::array<std::uint64_t," << (commitStateSamples_.size() + 63) / 64
            << "> commit_state_sample_dirty_bits{};\n";
    if (!shadowWordMasks_.empty()) {
        header << "    std::array<std::uint64_t," << shadowWordMasks_.size() << "> commit_shadow_dirty_bits{};\n"
            << "    static bool commit_shadows_pending(const std::uint64_t* first, const std::uint64_t* last) noexcept {\n"
            << "        return std::any_of(first, last, [](std::uint64_t word) { return word != 0; });\n"
            << "    }\n"
            << "    struct ShadowWordMask { std::size_t word; std::uint64_t mask; };\n";
        if (restoreConsumedSiblingBit_) {
            // No shadow is consumed until the helper returns. Restore the
            // current bit once, after publishing every sibling in the table.
            header << "    template<std::size_t N>\n"
                << "    void mark_commit_siblings(const ShadowWordMask (&masks)[N], std::size_t consumed) noexcept {\n"
                << "        const auto requested_word = consumed / 64;\n"
                << "        const auto word = std::min(requested_word, commit_shadow_dirty_bits.size() - 1);\n"
                << "        const auto bit = static_cast<std::uint64_t>(requested_word == word) << (consumed % 64);\n"
                << "        const auto previous = commit_shadow_dirty_bits[word] & bit;\n"
                << "        for (const auto& [target, mask] : masks)\n"
                << "            commit_shadow_dirty_bits[target] |= mask;\n"
                << "        commit_shadow_dirty_bits[word] = (commit_shadow_dirty_bits[word] & ~bit) | previous;\n"
                << "    }\n";
        } else {
            header << "    void mark_commit_siblings(std::span<const ShadowWordMask> masks, std::size_t consumed) noexcept {\n"
                << "        const auto consumed_word = consumed / 64;\n"
                << "        const auto consumed_mask = UINT64_C(1) << (consumed % 64);\n"
                << "        for (const auto [word, mask] : masks)\n"
                << "            commit_shadow_dirty_bits[word] |= mask & ~(word == consumed_word ? consumed_mask : UINT64_C(0));\n"
                << "    }\n";
        }
    }
    header << "    PerfCounters perf_{};\n    bool profileEnabled_ = WOLVRIX_GRHSIM_SN_TIMING;\n"
        << "    std::array<std::uint64_t,(WOLVRIX_GRHSIM_SN_TIMING ? " << computeOwners_.size() << " : 0)> snTimeTicks_{}, snTimeFires_{};\n";
    header << R"CPP(
    bool computeActivityEnabled_ = false;
    std::array<std::uint64_t, 8> computeActivityBins_{};
    std::vector<std::array<std::uint64_t, 8>> computeActivitySteps_;

    void record_compute_byte(std::uint8_t pending) noexcept {
        ++computeActivityBins_[std::popcount(pending) - 1];
    }

    void dump_compute_activity() const {
        const auto* path = std::getenv("WOLVRIX_GRHSIM_COMPUTE_PROFILE");
        if (!path) return;
        auto* out = std::fopen(path, "w");
        if (!out) throw std::runtime_error("cannot open WOLVRIX_GRHSIM_COMPUTE_PROFILE");
        std::fputs("compute_pass\tnonzero_bytes", out);
        for (unsigned i = 1; i <= 8; ++i) std::fprintf(out, "\tset_bits_%u", i);
        std::fputc('\n', out);
        std::size_t pass = 0;
        for (const auto& bins : computeActivitySteps_) {
            std::uint64_t nonzero_bytes = 0;
            for (const auto count : bins) nonzero_bytes += count;
            std::fprintf(out, "%zu\t%llu", ++pass, static_cast<unsigned long long>(nonzero_bytes));
            for (const auto count : bins) std::fprintf(out, "\t%llu", static_cast<unsigned long long>(count));
            std::fputc('\n', out);
        }
        if (std::fclose(out) != 0) throw std::runtime_error("cannot write WOLVRIX_GRHSIM_COMPUTE_PROFILE");
    }
)CPP";
    if (!counterSnapshot_.empty()) header << "    std::array<std::uint64_t," << counterSites_.size() << "> opExecCounts_{};\n    std::uint64_t opExecEvals_ = 0;\n";
    if (waveform_) header << "    struct WaveEntry { const void *data; std::size_t bytes; std::uint32_t width; bool real; fstHandle handle; std::vector<unsigned char> previous; bool valid; };\n"
        << "    fstWriterContext *waveform_ctx_ = nullptr;\n    std::vector<WaveEntry> waveform_entries_;\n"
        << "    bool waveform_enabled_ = false;\n    std::string waveform_path_ = \"grhsim.fst\";\n    std::uint64_t waveform_time_ = 0;\n";
    for (std::size_t i = 0; i < functionNames_.size(); ++i) {
        header << written[i].frameDeclaration;
        for (std::size_t j = 0; j < written[i].functions.size(); ++j)
            if (j || !publicFunctions_.contains(functionNames_[i])) header << written[i].functions[j].declaration;
    }
    header << "};\n";
    header.close(); finished(prefix_ + ".hpp");
    phase("header-written");
    // Declarations have been written. Keep only metadata needed by code-map.
    for (auto& group : written) {
        std::string().swap(group.frameDeclaration);
        for (auto& function : group.functions) std::string().swap(function.declaration);
    }
    const auto preamble = "#include \"" + prefix_ + ".hpp\"\n" + dpiDeclarations_;
    std::vector<std::string> sources;
    std::map<std::string, std::string> functionSources;
    std::ifstream bodyInput(bodyPath, std::ios::binary);
    bodyInput.exceptions(std::ios::badbit);
    if (!bodyInput) throw std::runtime_error("Cannot read generated function bodies");
    std::ofstream unit;
    unit.exceptions(std::ios::badbit | std::ios::failbit);
    std::uint64_t unitBytes = preamble.size();
    std::string unitPath;
    std::ostringstream manifest;
    manifest << "{\n  \"emitter\": " << quote(singleClock_ ? GrhSimSingleClockCpuStCpp::id : GrhSimCpuStCpp::id)
             << ",\n  \"top\": " << quote(graph_.symbol());
    if (inspectionArtifacts_) manifest << ",\n  \"code_map\": \"code-map.json\"";
    manifest << ",\n  \"activation_stats\": \"activation-stats.json\",\n  \"commit_stats\": \"commit-stats.json\",\n  \"private_mux_stats\": \"private-mux-stats.json\""
        << ",\n  \"readable_names\": true,\n  \"source_comments\": true,\n  \"readable_frames\": true"
        << ",\n  \"shadow_commit\": " << (shadowCommit_ ? "true" : "false")
        << ",\n  \"inline_supernodes\": " << (inlineSupernodes_ ? "true" : "false")
        << ",\n  \"branchless_publications\": " << (branchlessPublications_ ? "true" : "false")
        << ",\n  \"private_mux_regions\": " << (privateMuxRegionsEnabled_ ? "true" : "false")
        << ",\n  \"compact_boundaries\": " << (compactBoundaries_ ? "true" : "false")
        << ",\n  \"max_function_lines\": " << maxLines_ << ",\n  \"max_tu_bytes\": " << tuBytes_;
    if (inlineComputeSegmentBytes_) manifest << ",\n  \"inline_compute_segment_bytes\": " << inlineComputeSegmentBytes_;
    if (guardInlineComputeWords_) manifest << ",\n  \"guard_inline_compute_words\": true";
    if (commitDirtyHints_) manifest << ",\n  \"commit_dirty_hints\": true";
    if (nestedPrivateMuxRegions_) manifest << ",\n  \"nested_private_mux_regions\": true";
    if (fusePrivateMuxRegions_) manifest << ",\n  \"fuse_private_mux_regions\": true";
    if (prioritizeArrayWriters_) manifest << ",\n  \"prioritize_array_writers\": true";
    if (alignArrayWriterChunks_) manifest << ",\n  \"align_array_writer_chunks\": true";
    if (compactSupernodeExpressions_) manifest << ",\n  \"compact_supernode_expressions\": true";
    if (smallNextArrayBytes_) manifest << ",\n  \"small_next_array_bytes\": " << smallNextArrayBytes_;
    if (bitmapNextArrayRows_) manifest << ",\n  \"bitmap_next_array_rows\": true";
    if (compactComputeDispatch_) manifest << ",\n  \"compact_compute_dispatch\": true";
    if (sparseComputeWords_) manifest << ",\n  \"sparse_compute_words\": true";
    manifest
        << ",\n  \"array_view_elisions\": " << std::count_if(viewOnly_.begin(), viewOnly_.end(), [](const auto& entry) { return entry.second; })
        << ",\n  \"functions\": [\n";
    bool first = true;
    const auto flush = [&] {
        if (!unit.is_open()) return;
        unit.close(); finished(unitPath); sources.push_back(unitPath); unitBytes = preamble.size();
    };
    std::size_t definitionIndex = 0;
    const auto writeDefinition = [&](const WrittenFunction& function) {
        const auto bytes = definitions.at(definitionIndex++).bytes;
        if (unitBytes + bytes + compactComputeDispatch_ > tuBytes_) flush();
        if (!unit.is_open()) {
            unitPath = prefix_ + "_tu" + std::to_string(sources.size()) + ".cpp";
            unit.open(staging / unitPath, std::ios::binary); unit << preamble;
        }
        functionSources.emplace(function.name, prefix_ + "_tu" + std::to_string(sources.size()) + ".cpp");
        auto remaining = bytes;
        char buffer[65536];
        while (remaining) {
            const auto count = static_cast<std::streamsize>(std::min<std::uint64_t>(remaining, sizeof(buffer)));
            bodyInput.read(buffer, count);
            if (bodyInput.gcount() != count) throw std::runtime_error("Truncated generated function bodies");
            unit.write(buffer, count); remaining -= count;
        }
        unit.put('\n'); unitBytes += bytes + 1;
        if (!first) manifest << ",\n"; first = false;
        manifest << "    {\"name\":" << quote(function.name) << ",\"lines\":" << function.lines << "}";
    };
    for (std::size_t groupIndex = 0; groupIndex < written.size(); ++groupIndex) {
        if (const auto batch = computeBatchFunctionEnds_.find(groupIndex); batch != computeBatchFunctionEnds_.end()) {
            std::uint64_t batchBytes = 0;
            auto index = definitionIndex;
            for (auto j = groupIndex; j < batch->second; ++j)
                for (std::size_t k = 0; k < written[j].functions.size(); ++k)
                    batchBytes += definitions.at(index++).bytes + 1;
            if (preamble.size() + batchBytes <= tuBytes_) {
                if (unitBytes + batchBytes > tuBytes_) flush();
                ++colocatedComputeBatches_;
            }
        }
        for (const auto& function : written[groupIndex].functions) writeDefinition(function);
    }
    flush();
    timing_.mark("translation-units-written", {{"units", sources.size()}, {"definitions", definitions.size()}, {"body_bytes", writtenBytes_}});
    bodyInput.close(); std::filesystem::remove(bodyPath);
    if (inspectionArtifacts_) {
        std::ofstream output(staging / "code-map.json", std::ios::binary);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        codeMap(output, written, functionSources); output.close(); finished("code-map.json");
    }
    phase("code-map-written");
    std::vector<WrittenFunctions>().swap(written);
    if (!counterSnapshot_.empty()) {
        // Bind executable sources only; inspection artifacts are not part of
        // the counter ABI and may be exported independently.
        counterBindingFiles_ = sources; counterBindingFiles_.push_back(prefix_ + ".hpp");
        std::sort(counterBindingFiles_.begin(), counterBindingFiles_.end());
        counterBinding_ = counterBinding(staging);
        std::size_t replacements = 0;
        for (const auto& file : counterBindingFiles_) {
            std::ifstream input(staging / file, std::ios::binary);
            input.exceptions(std::ios::badbit);
            std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
            constexpr std::string_view placeholder = "__GRHSIM_EXECUTION_BINDING__";
            if (const auto offset = contents.find(placeholder); offset != std::string::npos) {
                contents.replace(offset, placeholder.size(), counterBinding_); ++replacements;
                if (contents.find(placeholder) != std::string::npos) ++replacements;
                std::ofstream output(staging / file, std::ios::binary);
                output.exceptions(std::ios::badbit | std::ios::failbit); output << contents; output.close();
            }
        }
        if (replacements != 1) throw std::invalid_argument("Execution counter source binding placeholder must be unique");
    }
    manifest << "\n  ],\n  \"sources\": [";
    for (std::size_t i = 0; i < sources.size(); ++i) manifest << (i ? "," : "") << quote(sources[i]);
    manifest << "],\n  \"readmem_fnv1a64\": {";
    first = true;
    for (const auto& [file, hash] : initFiles_) { manifest << (first ? "" : ",") << quote(file) << ':' << quote(hash); first = false; }
    manifest << "},\n  \"profile_time_unit\": \"cycles-on-x86_64-nanoseconds-elsewhere\""
        << ",\n  \"compute_functions\": [";
    for (std::size_t ordinal = 0; ordinal < computeOwners_.size(); ++ordinal) {
        const auto& key = computeOwners_[ordinal];
        manifest << (ordinal ? "," : "") << "{\"ordinal\":" << ordinal
                 << ",\"function\":" << quote(computeFunctionNames_[ordinal]) << ",\"partition\":[";
        for (std::size_t i = 0; i < key.size(); ++i) manifest << (i ? "," : "") << quote(key[i]);
        manifest << "],\"operation_symbols\":[";
        const auto& operations = members_.at(key);
        for (std::size_t i = 0; i < operations.size(); ++i)
            manifest << (i ? "," : "") << quote(graph_.symbolText(graph_.operationSymbol(operations[i])));
        manifest << "]}";
    }
    std::set<Key> leafOwners;
    for (const auto op : graph_.operations())
        for (const auto entry : graph_.opAttrRange(op)) if (entry.key() == sim::kPartition)
            leafOwners.insert(std::get<Key>(entry.value().toOwned()));
    manifest << "],\n  \"virtual_partition_count\": " << leafOwners.size();
    if (!counterSnapshot_.empty()) {
        manifest << ",\n  \"execution_counters\": " << counterMetadata();
        save("execution-counter-graph.json", counterSnapshot_);
    }
    manifest << "\n}\n";
    save("activation-stats.json", activationStats());
    save("commit-stats.json", commitStats());
    save("private-mux-stats.json", privateMuxStats());
    save("manifest.json", manifest.str());
    phase("manifest-and-activation-written");
    std::ostringstream make;
    make << ".DEFAULT_GOAL := all\nifeq ($(origin CXX),default)\nCXX := clang++\nendif\n"
        << "CXXFLAGS ?= -std=c++20 -O3 -fno-strict-aliasing\nAR ?= ar\nSOURCES :=";
    for (const auto& source : sources) make << ' ' << source;
    make << "\nOBJECTS := $(SOURCES:.cpp=.o)\nLIB := lib" << prefix_ << ".a\nPCH := " << prefix_ << ".hpp.pch\n";
    if (waveform_) {
#ifdef WOLVRIX_SOURCE_DIR
        make << "LIBFST_SRC_DIR := " << (std::filesystem::path(WOLVRIX_SOURCE_DIR) / "external/libfst/src").string() << '\n';
#else
        throw std::invalid_argument("FST emitter requires WOLVRIX_SOURCE_DIR");
#endif
        make << "CPPFLAGS += -I$(LIBFST_SRC_DIR)\nFST_OBJECTS := fstapi.o fastlz.o lz4.o\nCFLAGS ?= -O2 -D_GNU_SOURCE\n";
    }
    make << "all: $(LIB)\n$(LIB): $(OBJECTS) $(FST_OBJECTS)\n\t$(AR) rcs $@ $^\n"
        << "$(PCH): " << prefix_ << ".hpp\n\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) -x c++-header $< -o $@\n"
        << "%.o: %.cpp $(PCH)\n\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) -include-pch $(PCH) -c $< -o $@\n";
    if (waveform_) for (const auto source : {"fstapi", "fastlz", "lz4"}) make << source << ".o: $(LIBFST_SRC_DIR)/" << source << ".c\n\t$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@\n";
    make << ".PHONY: all\n"; save("Makefile", make.str());
    phase("generate-done");
    return files;
}

} // namespace

core::EmitResult GrhSimCpuStCpp::emitImpl(const core::Design& design, std::span<const core::Graph* const> tops, const core::EmitOptions& options) {
    return generate(design, tops, options, false);
}

core::EmitResult GrhSimSingleClockCpuStCpp::emitImpl(const core::Design& design, std::span<const core::Graph* const> tops,
                                                     const core::EmitOptions& options) {
    return generate(design, tops, options, true);
}

core::EmitResult GrhSimCpuCpp::generate(const core::Design& design, std::span<const core::Graph* const> tops,
                                       const core::EmitOptions& options, bool singleClock) {
    const std::string emitter(singleClock ? GrhSimSingleClockCpuStCpp::id : GrhSimCpuStCpp::id);
    EmitPhaseTiming timing("emit");
    timing.mark("start");
    std::filesystem::path staging;
    bool ownsStaging = false;
    try {
        if (tops.size() != 1) throw std::invalid_argument(emitter + " requires exactly one flattened top graph");
        const auto& graph = *tops[0];
        timing.mark("schedule-verification-start");
        const sim::CommitSchedule emptySchedule{};
        if (singleClock) {
            if (!sim::isEventFreeModel(graph) || sim::simulationStage(graph) != "event-free-activity-partitioned")
                throw std::invalid_argument(emitter + " requires event-free-activity-partition");
            if (const auto problem = sim::verifyGraph(graph); !problem.empty())
                throw std::invalid_argument(problem);
        }
        const auto& schedule = singleClock ? emptySchedule : sim::requireCommitSchedule(options.session, graph);
        timing.mark("schedule-verified", {{"commit_blocks", schedule.blocks.size()}});
        const auto destination = resolveOutputDir(options);
        if (std::filesystem::exists(destination) && !std::filesystem::is_empty(destination))
            throw std::invalid_argument(emitter + " output directory must be empty: " + destination.string());
        // Publish only a complete, validated model. Large artifacts are streamed
        // into private staging and removed together if any check fails.
        std::string counterSnapshot;
        if (const auto found = options.attributes.find("execution-counters"); found != options.attributes.end()) {
            if (found->second != "on" && found->second != "off") throw std::invalid_argument("execution-counters must be on or off");
            if (found->second == "on") {
                core::StoreJson serializer;
                core::StoreOptions storeOptions;
                storeOptions.topOverrides = {std::string(graph.symbol())};
                auto snapshot = serializer.storeToString(design, storeOptions);
                if (!snapshot) throw std::invalid_argument("Cannot bind execution counters to the native GRH snapshot");
                counterSnapshot = std::move(*snapshot);
            }
        }
        static std::atomic<uint64_t> nonce{0};
        do {
            staging = destination.parent_path() / (destination.filename().string() + ".staging-" + std::to_string(++nonce));
        } while (!std::filesystem::create_directories(staging));
        ownsStaging = true;
        std::vector<std::string> files;
        {
            CpuStEmitContext context(graph, schedule, options, singleClock, std::move(counterSnapshot));
            files = context.generate(staging);
        }
        timing.mark("context-released", {{"files", files.size()}});
        if (toggle(options, "inspection-artifacts", true)) {
            timing.mark("readable-dump-start");
            GrhsimReadableStore serializer(nullptr, options.session);
            core::StoreOptions snapshotOptions;
            snapshotOptions.topOverrides = {std::string(graph.symbol())};
            snapshotOptions.outputDir = staging.string();
            snapshotOptions.outputFilename = "grhsim.txt";
            if (!serializer.store(design, snapshotOptions).success)
                throw std::invalid_argument("Cannot export readable GRH snapshot");
            if (std::filesystem::file_size(staging / "grhsim.txt") > options.maxOutputFileBytes)
                throw std::invalid_argument("grhsim.txt exceeds maxOutputFileBytes");
            files.push_back("grhsim.txt");
            timing.mark("readable-dump-done");
        }
        core::EmitResult result;
        for (const auto& path : files) {
            result.artifacts.push_back((destination / path).string());
        }
        if (std::filesystem::exists(destination)) std::filesystem::remove(destination);
        std::filesystem::rename(staging, destination); staging.clear();
        timing.mark("published", {{"files", files.size()}});
        return result;
    } catch (const std::exception& error) {
        timing.mark("failed");
        if (ownsStaging && !staging.empty()) { std::error_code ignored; std::filesystem::remove_all(staging, ignored); }
        reportError(error.what(), emitter); return {false, {}};
    }
}
} // namespace wolvrix::lib::emit
