#include "transform/grhsim-emit/skeleton.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "../grhsim-partition/skeleton-decisions.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cctype>
#include <cstdlib>
#include <iterator>
#include <map>
#include <optional>
#include <tuple>
#include <unordered_map>

#include "shape-internal.hpp"
#include "shared-rows.hpp"

namespace wolvrix::lib::transform::emit {
namespace {

using Code = std::vector<ModelStatement>;
using Origin = std::shared_ptr<const CppOrigin>;
using partition::SkeletonOptions;
namespace plan = partition::skeleton_detail;

std::string continuationFlag(const ActivityPlan& activity)
{
    return activity.eventTwoLayer ? "again" : "changed";
}

Origin makeOrigin(bool enabled, core::OperationId operation,
                  std::vector<core::OperationId> additional = {},
                  partition::NodeId node = partition::noNode, bool synthetic = false)
{
    if (!enabled || !operation) return {};
    return std::make_shared<CppOrigin>(CppOrigin{operation, std::move(additional), node, synthetic});
}

ModelStatement takeStatement(Statement& statement, bool provenance, const Origin& fallback = {})
{
    if (provenance && statement.servedValue) {
        return {std::move(statement.code), std::make_shared<CppOrigin>(
            CppOrigin{{}, {}, fallback ? fallback->node : partition::noNode, true, statement.servedValue})};
    }
    auto origin = fallback;
    if (provenance && (statement.operation || !statement.provenanceOperations.empty())) {
        auto operation = statement.operation;
        auto additional = std::move(statement.additionalOperations);
        if (!operation) {
            operation = statement.provenanceOperations.front();
            additional.assign(statement.provenanceOperations.begin() + 1,
                              statement.provenanceOperations.end());
        } else {
            additional.insert(additional.end(), statement.provenanceOperations.begin(),
                              statement.provenanceOperations.end());
        }
        origin = makeOrigin(true, operation, std::move(additional),
                            fallback ? fallback->node : partition::noNode, !statement.operation);
    }
    ModelStatement result{std::move(statement.code), std::move(origin)};
    for (const auto& site : statement.valueSites) {
        auto valueOrigin = site.value ? std::make_shared<CppOrigin>(
            CppOrigin{{}, {}, partition::noNode, true, site.value}) : nullptr;
        result.sites.push_back({site.line, std::move(valueOrigin)});
    }
    return result;
}

Origin firstOrigin(std::span<const ModelStatement> statements)
{
    for (const auto& statement : statements) {
        if (statement.origin) return statement.origin;
        if (!statement.sites.empty()) return statement.sites.front().origin;
    }
    return {};
}

Origin scaffold(const Origin& origin)
{
    if (!origin || origin->synthetic) return origin;
    return makeOrigin(true, origin->operation, origin->additionalOperations, origin->node, true);
}

Origin nodeOrigin(const partition::Schedule& schedule, partition::NodeId node, bool provenance)
{
    if (!provenance || schedule.nodes[node].members.empty()) return {};
    return std::make_shared<CppOrigin>(CppOrigin{{}, {}, node, true});
}

std::vector<core::detail::FirrtlProvenance> collectNodeProvenance(
    const core::Graph& graph, const partition::Schedule& schedule, std::size_t threads)
{
    using core::detail::FirrtlSource;
    const auto order = [](const FirrtlSource& source) {
        return std::tie(source.file, source.line, source.instance, source.module, source.scala);
    };
    const auto less = [&](const FirrtlSource& a, const FirrtlSource& b) { return order(a) < order(b); };
    std::vector<core::detail::FirrtlProvenance> result(schedule.nodes.size());
    simplify::parallelFor(schedule.nodes.size(), threads, [&](std::size_t node) {
        std::map<FirrtlSource, std::size_t, decltype(less)> votes(less);
        auto& combined = result[node];
        combined.synthetic = true;
        for (const auto operation : schedule.nodes[node].members) {
            const auto provenance = core::detail::firrtlProvenance(graph, operation);
            if (!provenance.sources.empty()) ++votes[provenance.sources.front()];
        }
        std::vector<const typename decltype(votes)::value_type*> ranked;
        ranked.reserve(votes.size());
        for (const auto& vote : votes) ranked.push_back(&vote);
        std::ranges::sort(ranked, [&](const auto* a, const auto* b) {
            if (a->second != b->second) return a->second > b->second;
            return less(a->first, b->first);
        });
        // A node-level dispatch uses its members' primary statements, weighted
        // by member count. Retain the largest contributors up to the IR limit.
        constexpr std::size_t limit = 8;
        const auto retained = std::min(limit, ranked.size());
        combined.sources.reserve(retained);
        for (std::size_t i = 0; i < retained; ++i) combined.sources.push_back(ranked[i]->first);
        combined.truncated = ranked.size() - retained;
    });
    return result;
}

void addFunction(std::vector<ModelFunction>& functions, std::string result, std::string name,
                 std::string parameters, Code statements, bool isPublic = false,
                 std::string qualifiers = {}, std::string arguments = {}, Origin entryOrigin = {})
{
    functions.push_back({std::move(result), std::move(name), std::move(parameters),
                         std::move(qualifiers), std::move(statements), isPublic,
                         std::move(arguments), std::move(entryOrigin)});
}

void appendFunctions(std::vector<ModelFunction>& result, std::vector<ModelFunction> batch)
{
    result.insert(result.end(), std::make_move_iterator(batch.begin()),
                  std::make_move_iterator(batch.end()));
}

Code takeCode(std::vector<Statement>& statements, bool provenance, const Origin& fallback = {})
{
    Code code;
    code.reserve(statements.size());
    for (auto& statement : statements)
        code.push_back(takeStatement(statement, provenance, fallback));
    statements = {};
    return code;
}

// The leaf helpers retain the phase's arguments and have their own scope.
Code splitBody(std::vector<ModelFunction>& functions, const std::string& name,
               std::string_view parameters, std::string_view arguments,
               std::string_view qualifiers, Code body, std::size_t maxOps)
{
    std::size_t depth = 0;
    for (const auto& level : plan::planBodyBatches(body.size(), maxOps)) {
        Code calls;
        for (std::size_t offset = 0; offset < level.size; offset += level.limit) {
            const auto count = std::min(level.limit, level.size - offset);
            const auto helper = name + "_batch_" + std::to_string(depth) + "_" +
                                std::to_string(calls.size());
            const auto first = body.begin() + offset;
            Code fragment(std::make_move_iterator(first), std::make_move_iterator(first + count));
            auto origin = scaffold(firstOrigin(fragment));
            addFunction(functions, "void", helper, std::string(parameters), std::move(fragment),
                        false, std::string(qualifiers), {}, origin);
            calls.emplace_back(helper + "(" + std::string(arguments) + ");", std::move(origin));
        }
        body = std::move(calls);
        ++depth;
    }
    return body;
}

void addPhase(std::vector<ModelFunction>& functions, const std::string& name,
              std::vector<Statement>& statements, std::size_t maxOps, bool provenance,
              bool passesChanged = false, bool keepScope = false, const Origin& fallback = {})
{
    const std::string parameters = passesChanged ? "bool& changed" : "";
    auto body = takeCode(statements, provenance, fallback);
    if (!keepScope)
        body = splitBody(functions, name, parameters, passesChanged ? "changed" : "",
                         "", std::move(body), maxOps);
    auto origin = scaffold(firstOrigin(body));
    addFunction(functions, "void", name, parameters, std::move(body), false, {}, {}, std::move(origin));
}

// Clear a bit before calling its producer. Publications can set later bits
// in this very word, so each iteration must consult the live mask.
Code dirtyDispatch(Code calls, std::string_view field, bool pulses, bool count, std::size_t firstWord = 0)
{
    Code words;
    for (std::size_t begin = 0; begin < calls.size(); begin += activityWordBits) {
        const auto dirty = std::string(field) + "[" + std::to_string(firstWord + begin / activityWordBits) + "]";
        std::string code = "{\n";
        if (pulses) code += "std::uint64_t pulseMask = 0;\n";
        code += "while (const auto bits = " + dirty + ") {\n"
                "    const auto bit = static_cast<unsigned>(__builtin_ctzll(bits));\n"
                "    const auto mask = std::uint64_t{1} << bit;\n"
                "    " + dirty + " &= ~mask;\n";
        if (pulses) code += "    bool fired = false;\n";
        code += "    switch (bit) {\n";
        const auto end = std::min(begin + activityWordBits, calls.size());
        for (auto i = begin; i < end; ++i)
            code += "    case " + std::to_string(i - begin) + ": " + calls[i].code + " break;\n";
        code += "    }\n";
        if (pulses) code += "    has_event |= fired;\n    if (fired) pulseMask |= mask;\n";
        if (count) code += "    ++grh_count_event_blocks_;\n";
        code += "}\n";
        // Revisit delivered pulses on the next scan, even in an unrelated domain.
        if (pulses) code += dirty + " |= pulseMask;\n";
        words.emplace_back(code + "}", calls[begin].origin);
    }
    return words;
}

// Dirty masks are only read by the caller, after this leaf returns. Match
// complete generated lvalues at line starts, never embedded literals.
void localizeDirtyWords(Code& body, const Origin& origin, bool concurrent)
{
    std::map<std::string, std::string> locals;
    for (auto& statement : body) {
        auto& text = statement.code;
        for (std::size_t pos = 0; pos < text.size();) {
            const auto newline = text.find('\n', pos);
            const auto line = std::string_view(text).substr(pos, newline - pos);
            const auto next = newline == text.npos ? text.size() : newline + 1;
            std::string field, local, update;
            if (line == "Sync::setFlag(need_output_);") {
                field = "need_output_";
                update = " = true;";
            } else if (line.starts_with("Sync::orFlag(need_output_, ") ||
                       line.starts_with("Sync::orDirty(")) {
                const auto open = line.find('(') + 1;
                const auto comma = line.find(", ", open);
                if (comma != line.npos && line.ends_with(");")) {
                    field = line.substr(open, comma - open);
                    update = " |= " + std::string(line.substr(comma + 2, line.size() - comma - 4)) + ";";
                }
            }
            if (field == "need_output_") {
                local = "grh_local_need_output";
            } else if (field.ends_with(']')) {
                const auto index = field.find('[');
                if (index != field.npos && field.find_first_not_of("0123456789", index + 1) == field.size() - 1)
                    local = "grh_local_" + field.substr(0, index) + field.substr(index + 1, field.size() - index - 2);
            }
            if (local.empty()) {
                pos = next;
                continue;
            }
            locals.try_emplace(field, local);
            text.replace(pos, line.size(), local + update);
            pos = next - line.size() + local.size() + update.size();
        }
    }
    if (locals.empty()) return;
    Code declarations;
    for (const auto& [field, local] : locals) {
        declarations.emplace_back(field == "need_output_" ? "bool " + local + " = false;" :
                                  "std::uint64_t " + local + " = 0;", origin);
        if (!concurrent || field.starts_with("event_dirty_"))
            body.emplace_back(field + " |= " + local + ";", origin);
        else if (field == "need_output_")
            body.emplace_back("Sync::orFlag(" + field + ", " + local + ");", origin);
        else
            body.emplace_back("Sync::orDirty(" + field + ", " + local + ");", origin);
    }
    body.insert(body.begin(), std::make_move_iterator(declarations.begin()),
                std::make_move_iterator(declarations.end()));
}

template<typename Emit>
Code poolDispatch(const std::string& name, std::size_t threads, unsigned mode, Emit emit)
{
    Code code{"return mt_pool_.run(" + std::to_string(mode) +
              ", [](void* self, std::uint32_t thread) {", "    switch (thread) {"};
    for (std::size_t t = 0; t < threads; ++t) {
        const auto id = std::to_string(t);
        const auto child = name + "_" + id;
        emit(child, t);
        code.emplace_back("    case " + id + ": return static_cast<Impl*>(self)->" + child + "();");
    }
    code.emplace_back("    default: return false;");
    code.emplace_back("    }");
    code.emplace_back("}, this);");
    return code;
}

void addCone(std::vector<ModelFunction>& functions, const std::string& name,
             std::vector<Statement>& statements, std::span<const std::size_t> blocks,
             std::size_t maxOps, bool provenance, const ActivityPlan* event = nullptr,
             std::string_view dirty = {})
{
    const bool returnsEvent = event && event->eventTwoLayer;
    if (returnsEvent && event->eventBlockCount) dirty = "event_dirty_";
    Code dispatch;
    if (blocks.empty() || (blocks.size() == 1 && dirty.empty())) {
        dispatch = takeCode(statements, provenance);
    } else {
        const std::string parameters = returnsEvent ? "[[maybe_unused]] bool& __restrict__ has_event" : "";
        const std::string arguments = returnsEvent ? "has_event" : "";
        std::size_t offset = 0;
        for (const auto end : blocks) {
            const auto leaf = name + "_scope_" + std::to_string(dispatch.size());
            Code body;
            for (; offset < end; ++offset)
                body.push_back(takeStatement(statements[offset], provenance));
            auto origin = scaffold(firstOrigin(body));
            localizeDirtyWords(body, origin, returnsEvent && !event->eventLanes.empty());
            addFunction(functions, "void", leaf, parameters, std::move(body), false, {}, {}, origin);
            const auto args = returnsEvent && !dirty.empty() ? "fired" : arguments;
            dispatch.emplace_back(leaf + "(" + args + ");", std::move(origin));
        }
        statements = {};
        if (returnsEvent && !event->eventLanes.empty()) {
            const auto& lanes = event->eventLanes;
            std::size_t first = 0;
            const auto sequence = [&](ActivityPlan::EventLane lane) {
                Code calls(dispatch.begin() + first, dispatch.begin() + first + lane.count);
                first += lane.count;
                return dirtyDispatch(std::move(calls), dirty, true, false, lane.firstWord);
            };
            auto prefix = sequence(lanes.front());
            const auto run = name + "_run";
            auto pool = poolDispatch(run, lanes.size() - 1, 3, [&](const auto& child, auto t) {
                auto body = sequence(lanes[t + 1]);
                body = splitBody(functions, child, "bool& has_event", "has_event", "", std::move(body), maxOps);
                body.insert(body.begin(), "bool has_event = false;");
                body.emplace_back("return has_event;");
                addFunction(functions, "bool", child, "", std::move(body));
            });
            addFunction(functions, "bool", run, "", std::move(pool));
            const auto totalDirtyWords = 1 + (event->eventBlockCount - 1) / activityWordBits;
            const auto parallelFirst = lanes.size() > 1 ? lanes[1].firstWord : totalDirtyWords;
            const auto workers = lanes.size() - 1;
            if (parallelFirst < totalDirtyWords) {
                std::string tail = "{\n";
                if (totalDirtyWords - parallelFirst <= 16) {
                    std::string popExpr;
                    for (auto w = parallelFirst; w < totalDirtyWords; ++w) {
                        if (!popExpr.empty()) popExpr += " + ";
                        popExpr += "static_cast<unsigned>(__builtin_popcountll(" + std::string(dirty) +
                                   "[" + std::to_string(w) + "]))";
                    }
                    tail += "const unsigned grh_dirty_events = " + popExpr + ";\n";
                } else {
                    tail += "unsigned grh_dirty_events = 0;\n";
                    tail += "for (std::size_t grh_w = " + std::to_string(parallelFirst) +
                            "; grh_w < " + std::to_string(totalDirtyWords) +
                            " && grh_dirty_events <= 17; ++grh_w) "
                            "grh_dirty_events += static_cast<unsigned>(__builtin_popcountll(" +
                            std::string(dirty) + "[grh_w]));\n";
                }
                tail += "if (grh_dirty_events > 16) {\n    has_event |= " + run + "();\n"
                        "} else if (grh_dirty_events != 0) {\n";
                for (std::size_t t = 0; t < workers; ++t)
                    tail += "    has_event |= " + run + "_" + std::to_string(t) + "();\n";
                tail += "}\n}";
                prefix.emplace_back(std::move(tail));
            } else {
                prefix.emplace_back("has_event |= " + run + "();");
            }
            dispatch = std::move(prefix);
        } else if (!dirty.empty()) {
            dispatch = dirtyDispatch(std::move(dispatch), dirty, returnsEvent, returnsEvent && event->dynamicCounts);
        }
        dispatch = splitBody(functions, name, parameters, arguments, "", std::move(dispatch), maxOps);
    }
    auto origin = scaffold(firstOrigin(dispatch));
    if (returnsEvent) {
        if (dispatch.empty()) {
            dispatch.emplace_back("return false;");
        } else {
            dispatch.insert(dispatch.begin(), "bool has_event = false;");
            if (event->dynamicCounts) {
                const auto count = std::max<std::size_t>(1, blocks.size());
                dispatch.insert(dispatch.begin(), "grh_count_event_total_ += " + std::to_string(count) + ";");
                if (!event->eventBlockCount)
                    dispatch.insert(dispatch.begin(), "grh_count_event_blocks_ += " + std::to_string(count) + ";");
            }
            dispatch.emplace_back("return has_event;");
        }
    }
    addFunction(functions, returnsEvent ? "bool" : "void", name, "", std::move(dispatch),
                false, {}, {}, std::move(origin));
}

std::string wordMask(std::uint64_t mask)
{
    std::array<char, 16> digits{};
    const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), mask, 16).ptr;
    return "0x" + std::string(digits.data(), end) + "ULL";
}

std::string dirtyAll(std::string field, std::size_t blocks)
{
    std::string code = field + ".fill(~std::uint64_t{0});\n";
    if (const auto tail = blocks % activityWordBits)
        code += field + ".back() = " + wordMask((std::uint64_t{1} << tail) - 1) + ";\n";
    return code;
}

std::string dirtyBlocks(std::string_view field, std::span<const std::size_t> blocks,
                        std::string_view maskExpr)
{
    std::string code;
    for (std::size_t i = 0; i < blocks.size();) {
        const auto word = blocks[i] / activityWordBits;
        std::uint64_t mask = 0;
        do {
            mask |= std::uint64_t{1} << (blocks[i++] % activityWordBits);
        } while (i < blocks.size() && blocks[i] / activityWordBits == word);
        auto bits = wordMask(mask);
        if (!maskExpr.empty()) bits = "(" + std::string(maskExpr) + " & " + bits + ")";
        const auto dst = std::string(field) + "[" + std::to_string(word) + "]";
        code += "Sync::orDirty(" + dst + ", " + bits + ");\n";
    }
    return code;
}

void addTable(Skeleton& model, const std::string& name, const plan::ActivityTable& table)
{
    using Lookup = plan::ActivityTable::Lookup;
    if (table.lookup == Lookup::Empty) {
        addFunction(model.functions, "std::size_t", name, "std::size_t", {"return 0;"});
        return;
    }
    const auto& entries = table.entries;
    const auto shardSize = table.shardSize;
    std::vector<std::string> shards;
    for (std::size_t begin = 0; begin < entries.size(); begin += shardSize) {
        const auto end = begin + std::min(shardSize, entries.size() - begin);
        const auto data = model.fileStem + "_" + name + "_data_" + std::to_string(shards.size());
        model.tables.push_back({data, {entries.begin() + begin, entries.begin() + end}});
        shards.push_back(data);
    }
    if (table.lookup == Lookup::Direct) {
        model.privateMembers.push_back("static std::size_t " + name + "(std::size_t index) { return " +
                                       shards.front() + "[index]; }");
        return;
    }
    Code body{"static constexpr const std::size_t* data[] = {"};
    for (const auto& shard : shards)
        body.push_back("    " + shard + ",");
    body.push_back("};");
    body.push_back("return data[index / " + std::to_string(shardSize) +
                   "][index % " + std::to_string(shardSize) + "];");
    addFunction(model.functions, "std::size_t", name, "std::size_t index", std::move(body));
}

void addMaskRows(Skeleton& model, const std::string& name, const plan::ActivityTables::MaskRows& rows)
{
    addTable(model, name + "_offset", rows.offsets);
    addTable(model, name + "_entry", rows.entries);
}

bool separateTaskBytes(const Skeleton& model, const ActivityPlan& activity)
{
    return model.simThreads > 2 && activity.gsimByteDispatch && !activity.taskEnd.empty();
}

std::string activityStorage(const Skeleton& model, const ActivityPlan& activity, std::size_t bytes)
{
    if (!separateTaskBytes(model, activity))
        return "alignas(64) std::array<std::uint8_t, " + std::to_string(bytes) + "> active_{};";

    // Keep a shared endpoint byte intact. Align the first byte starting
    // in each new task, so all full-byte spans in that task stay contiguous.
    std::string offsets;
    std::size_t size = 0, end = 0;
    for (std::size_t b = 0; b < bytes; ++b) {
        if (b * 8 >= end && b * 8 < activity.taskEnd.size()) {
            end = activity.taskEnd[b * 8];
            size = (size + 63) / 64 * 64;
        }
        if (b % 16 == 0) offsets += "\n        ";
        offsets += std::to_string(size++) + ",";
    }
    return "struct alignas(64) ActivityBytes {\n"
           "    static constexpr std::size_t offsets[] = {" + offsets + "\n    };\n"
           "    std::array<std::uint8_t, " + std::to_string(size) + "> bytes{};\n"
           "    std::uint8_t& operator[](std::size_t b) { return bytes[offsets[b]]; }\n"
           "    const std::uint8_t& operator[](std::size_t b) const { return bytes[offsets[b]]; }\n"
           "    void fill(std::uint8_t value) { bytes.fill(value); }\n"
           "} active_{};";
}

void addByteActivity(Skeleton& model, const ActivityPlan& activity)
{
    // Pad the final group for wide notification writes, as in the GSIM path.
    const auto bytes = ((activity.slots.size() + activityWordBits - 1) / activityWordBits) * 8;
    model.privateMembers.insert(model.privateMembers.begin(), activityStorage(model, activity, bytes));
    model.privateMembers.emplace_back(R"CPP(template <std::size_t Words = 1>
bool hasActivity(std::size_t word) const {
    std::uint64_t acc = 0;
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#endif
    for (std::size_t i = 0; i < Words; ++i) {
        // Whole-word guards are emitted only inside the owning task.
        std::uint64_t bits;
        std::memcpy(&bits, &active_[(word + i) * 8], sizeof(bits));
        acc |= bits;
#if defined(__clang__) && defined(__x86_64__)
        // Keep the reduction scalar even after unrolling exposes it to SLP.
        __asm__("" : "+r"(acc));
#endif
    }
    return acc != 0;
}
static std::uint64_t scalarActivityMask(std::uint64_t bits) {
#if defined(__clang__) && defined(__x86_64__)
    // Keep independent contributions to a multi-byte OR reduction scalar.
    __asm__("" : "+r"(bits));
#endif
    return bits;
}
template <class Word>
static Word loadActivity(const std::uint8_t* p) {
    // Only whole bytes inside one task reach this span. taskActive
    // tests shared endpoint bytes separately with Sync::loadByte.
    Word word;
    std::memcpy(&word, p, sizeof(word));
    return word;
}
template <std::size_t Bytes>
std::uint64_t takeByteActivity(std::size_t first) {
    static_assert(Bytes >= 1 && Bytes <= 8);
    auto* const bytes = &active_[first];
    std::uint64_t bits = 0;
    if constexpr (std::endian::native == std::endian::little) {
        std::memcpy(&bits, bytes, Bytes);
        if (bits) std::memset(bytes, 0, Bytes);
    } else {
#pragma unroll
        for (std::size_t i = 0; i < Bytes; ++i) {
            const auto value = Sync::loadByte(bytes[i]);
            if (value) Sync::clearByte(bytes[i], 255);
            bits |= static_cast<std::uint64_t>(value) << (8 * i);
        }
    }
    return bits;
}
template <std::size_t Bytes>
bool hasByteActivity(std::size_t first) const {
    static_assert(Bytes >= 1 && Bytes <= 32);
    const auto* p = &active_[first];
    if constexpr (Bytes == 1) {
        return Sync::loadByte(p[0]) != 0;
    } else if constexpr (Bytes <= 3) {
        auto bits = loadActivity<std::uint16_t>(p);
        if constexpr (Bytes == 3) bits |= Sync::loadByte(p[2]);
        return bits != 0;
    } else if constexpr (Bytes < 8) {
        auto bits = loadActivity<std::uint32_t>(p);
        if constexpr (Bytes > 4) bits |= loadActivity<std::uint32_t>(p + Bytes - 4);
        return bits != 0;
    } else {
        auto bits = loadActivity<std::uint64_t>(p);
        if constexpr (Bytes > 16) bits |= loadActivity<std::uint64_t>(p + 8);
        if constexpr (Bytes > 24) bits |= loadActivity<std::uint64_t>(p + 16);
        if constexpr (Bytes > 8) bits |= loadActivity<std::uint64_t>(p + Bytes - 8);
        return bits != 0;
    }
}
bool hasByteActivitySpan(std::size_t first, std::size_t count) const {
    const auto* p = &active_[first];
    for (; count >= 8; count -= 8, p += 8)
        if (loadActivity<std::uint64_t>(p)) return true;
    for (; count; --count, ++p)
        if (Sync::loadByte(*p)) return true;
    return false;
}
template <std::size_t Begin, std::size_t End>
bool taskActive() const {
    constexpr auto first = Begin / 8, last = (End - 1) / 8;
    constexpr auto lo = static_cast<std::uint8_t>(255U << (Begin % 8));
    constexpr auto hi = static_cast<std::uint8_t>(255U >> (7 - (End - 1) % 8));
    if constexpr (first == last) {
        return (Sync::loadByte(active_[first]) & lo & hi) != 0;
    } else {
        if (Sync::loadByte(active_[first]) & lo) return true;
        if (Sync::loadByte(active_[last]) & hi) return true;
        return hasByteActivitySpan(first + 1, last - first - 1);
    }
}
template<bool Track = true>
std::uint64_t mergeActivityWord(std::size_t word, std::uint64_t mask) {
    const auto first = word * 8;
    auto* const bytes = &active_[first];
    if constexpr (SimThreads == 1 && std::endian::native == std::endian::little) {
        std::uint64_t previous;
        std::memcpy(&previous, bytes, sizeof(previous));
        const auto next = previous | mask;
        std::memcpy(bytes, &next, sizeof(next));
        return mask & ~previous;
    } else {
        std::uint64_t added = 0;
        while (mask) {
            const auto shift = std::countr_zero(mask) & ~7;
            const auto bits = static_cast<std::uint8_t>(mask >> shift);
            auto& dst = active_[first + shift / 8];
            if constexpr (!Track) Sync::orByte(dst, bits);
            else added |= static_cast<std::uint64_t>(bits & ~Sync::orByte(dst, bits)) << shift;
            mask &= ~(std::uint64_t{255} << shift);
        }
        return added;
    }
}
void activateWord(std::size_t word, std::uint64_t mask) {
    mergeActivityWord<false>(word, mask);
})CPP");
    if (activity.dynamicCounts) model.privateMembers.emplace_back(
        R"CPP(bool activateComputeByte(std::size_t word, std::uint64_t mask, std::uint64_t backward,
                         std::size_t publisherSlot, std::uint8_t* pendingByte,
                         std::uint8_t eligibleByte) {
    if (pendingByte && word == publisherSlot / 64) {
        const auto shift = (publisherSlot % 64) & ~std::size_t{7};
        const auto later = static_cast<std::uint8_t>(0xffU << (publisherSlot % 8 + 1));
        const auto local = static_cast<std::uint8_t>((mask >> shift) & eligibleByte & later);
        grh_count_attempts_ += __builtin_popcount(local);
        grh_count_transitions_ += __builtin_popcount(static_cast<std::uint8_t>(local & ~*pendingByte));
        *pendingByte |= local;
        mask &= ~(static_cast<std::uint64_t>(local) << shift);
    }
    return (countActive(word, mask) & backward) != 0;
})CPP");
}

} // namespace

void skeleton_detail::addActivity(Skeleton& model, const ActivityPlan& activity, const SkeletonOptions& options,
                                  std::size_t shardSize)
{
    const bool trackTopActive = activity.parallel && activity.eventTwoLayer && activity.gsimByteDispatch &&
        !options.dynamicCounts && !activity.perfCounters && !model.sampleState;
    if (model.snapshot) {
        model.snapshotFields.push_back(separateTaskBytes(model, activity) ? "active_.bytes" : "active_");
        if (activity.indexedWords()) model.snapshotFields.push_back("nonempty_");
        if (activity.eventTwoLayer) model.snapshotFields.push_back("need_event_");
        if (trackTopActive) model.snapshotFields.push_back("may_have_top_active_");
        if (activity.eventBlockCount) model.snapshotFields.push_back("event_dirty_");
        if (activity.incrementalOutput()) {
            model.snapshotFields.push_back("need_output_");
            if (activity.outputBlockCount) model.snapshotFields.push_back("output_dirty_");
            if (activity.afterOutputBatchCount) model.snapshotFields.push_back("output_port_dirty_");
        }
    }
    const auto words = activity.slots.size() / activityWordBits +
        (activity.slots.size() % activityWordBits != 0);
    model.privateMembers.emplace_back("static constexpr std::size_t SimThreads = " +
                                      std::to_string(model.simThreads) + ";");
    model.privateMembers.emplace_back("using Sync = grh_runtime::Sync<(SimThreads > 1)>;");
    if (activity.gsimByteDispatch)
        addByteActivity(model, activity);
    else
        model.privateMembers.push_back("std::array<std::uint64_t, " + std::to_string(words) + "> active_{};");
    if (activity.indexedWords()) {
        const auto groups = (words + activityWordBits - 1) / activityWordBits;
        model.privateMembers.push_back("std::array<std::uint64_t, " + std::to_string(groups) + "> nonempty_{};");
        model.privateMembers.push_back(
            "void activateWord(std::size_t word, std::uint64_t mask) {\n"
            "    active_[word] |= mask;\n"
            "    nonempty_[word / 64] |= static_cast<std::uint64_t>(mask != 0) << (word % 64);\n"
            "}");
    }
    if (activity.eventTwoLayer)
        model.privateMembers.push_back("bool need_event_ = false;");
    if (trackTopActive)
        model.privateMembers.push_back("bool may_have_top_active_ = true;");
    const auto addDirty = [&](std::string name, std::size_t count) {
        if (!count) return;
        const std::string align = name == "event_dirty_" && !activity.eventLanes.empty() ? "alignas(64) " : "";
        model.privateMembers.push_back(align + "std::array<std::uint64_t, " +
            std::to_string(1 + (count - 1) / activityWordBits) + "> " + name + "{};");
    };
    addDirty("event_dirty_", activity.eventBlockCount);
    if (activity.incrementalOutput()) {
        model.privateMembers.push_back("bool need_output_ = true;");
        addDirty("output_dirty_", activity.outputBlockCount);
        addDirty("output_port_dirty_", activity.afterOutputBatchCount);
    }
    if (options.dynamicCounts) {
        const auto nodes = std::to_string(activity.slots.size());
        model.privateMembers.push_back("std::array<std::uint64_t, " + nodes + "> grh_count_exec_{};");
        model.privateMembers.push_back("std::array<std::uint64_t, " + nodes + "> grh_count_changed_{};");
        model.privateMembers.push_back(activity.parallel ?
            "std::atomic<std::uint64_t> grh_count_attempts_{}, grh_count_transitions_{};" :
            "std::uint64_t grh_count_attempts_{}, grh_count_transitions_{};");
        model.privateMembers.push_back(
            "static std::uint64_t dynamicCountEnv(const char* key, std::uint64_t fallback);");
        model.privateMembers.push_back("static std::string dynamicCountPath();");
        model.privateMembers.push_back("std::string grh_count_path_ = dynamicCountPath();");
        model.privateMembers.push_back(
            "std::uint64_t grh_count_offset_ = dynamicCountEnv(\"WOLVRIX_GRHSIM_COUNTS_EVAL_OFFSET\", 0);");
        model.privateMembers.push_back(
            "std::uint64_t grh_count_stride_ = dynamicCountEnv(\"WOLVRIX_GRHSIM_COUNTS_EVALS_PER_CYCLE\", 1);");
        model.privateMembers.push_back("void observeDynamicCounts();");
        model.privateMembers.push_back("void saveDynamicCounts(const char* suffix) const noexcept;");
        const std::string update = activity.indexedWords() ? "    activateWord(word, mask);\n" : "    active_[word] |= mask;\n";
        if (activity.gsimByteDispatch) model.privateMembers.push_back(
            "std::uint64_t countActive(std::size_t word, std::uint64_t mask) {\n"
            "    const auto newlyActive = mergeActivityWord(word, mask);\n"
            "    grh_count_attempts_ += __builtin_popcountll(mask);\n"
            "    grh_count_transitions_ += __builtin_popcountll(newlyActive);\n"
            "    return newlyActive;\n"
            "}");
        else if (activity.preciseRoundContinuation) model.privateMembers.push_back(
            "std::uint64_t countActive(std::size_t word, std::uint64_t mask) {\n"
            "    const auto newlyActive = mask & ~active_[word];\n"
            "    grh_count_attempts_ += __builtin_popcountll(mask);\n"
            "    grh_count_transitions_ += __builtin_popcountll(newlyActive);\n" + update +
            "    return newlyActive;\n"
            "}");
        else model.privateMembers.push_back(
            "void countActive(std::size_t word, std::uint64_t mask) {\n"
            "    grh_count_attempts_ += __builtin_popcountll(mask);\n"
            "    grh_count_transitions_ += __builtin_popcountll(mask & ~active_[word]);\n" + update +
            "}");
    }
    const std::string update = activity.indexedWords() ? "    activateWord(word, mask);\n" :
                                                       "    active_[word] = previous | mask;\n";
    if (activity.preciseRoundContinuation) model.privateMembers.push_back(
        "bool activateBackward(std::size_t word, std::uint64_t mask, std::uint64_t backward) {\n" +
        std::string(options.dynamicCounts
            ? "    return (countActive(word, mask) & backward) != 0;\n"
            : activity.gsimByteDispatch ? "    return (mergeActivityWord(word, mask) & backward) != 0;\n"
            : "    const auto previous = active_[word];\n" + update +
              "    return (mask & backward & ~previous) != 0;\n") +
        "}");
    if (activity.preciseRoundContinuation && activity.activityWordRegisters) model.privateMembers.push_back(
        "static bool activateBackwardInWord(std::uint64_t& activeWord, std::uint64_t mask, std::uint64_t backward) {\n"
        "    const auto previous = activeWord;\n"
        "    activeWord |= mask;\n"
        "    return (mask & backward & ~previous) != 0;\n"
        "}");
    const auto activateSlot = activity.gsimByteDispatch && !activity.dynamicCounts
        ? "Sync::orByte(active_[node / 8], static_cast<std::uint8_t>(1U << (node % 8)));"
        : activity.markActive("node / 64", "std::uint64_t{1} << (node % 64)");
    model.privateMembers.push_back("void setActive(std::size_t node) { " + activateSlot + " }");
    // A byte dispatcher publishes the writer word at the call site. The shared
    // tables handle only other words, without taking the address of the snapshot.
    const bool localWord = activity.byteDispatch();
    const std::string byteParameters = localWord ? ", std::size_t publisherWord" : activity.gsimByteDispatch
        ? ", std::size_t publisherSlot, std::uint8_t* pendingByte, std::uint8_t eligibleByte" : "";
    const auto updateForward = [&](std::string_view word, std::string_view mask) {
        if (localWord) return "if (" + std::string(word) + " != publisherWord) " + activity.markActive(word, mask);
        if (!activity.gsimByteDispatch) return activity.markActive(word, mask);
        return "activateComputeByte(" + std::string(word) + ", " + std::string(mask) +
               ", 0, publisherSlot, pendingByte, eligibleByte);";
    };
    const auto updateBackward = [&](std::string_view mask, std::string_view backward) {
        const std::string arguments = "word, " + std::string(mask) + ", " + std::string(backward);
        if (localWord) return "(word != publisherWord && activateBackward(" + arguments + "));";
        return activity.gsimByteDispatch ? "activateComputeByte(" + arguments +
            ", publisherSlot, pendingByte, eligibleByte);" : "activateBackward(" + arguments + ");";
    };
    const auto tables = plan::planValueActivityTables(activity, shardSize);
    if (tables.values) {
        addMaskRows(model, "value_readers", *tables.values);
        if (localWord) {
            // Forward rows contain (word, mask) pairs. The caller has already
            // checked for a change and excluded the live snapshot's word.
            addFunction(model.functions, "void", "activateValue",
                        "std::size_t value, std::size_t first, std::size_t last", {
                "const auto base = value_readers_offset(value);",
                "const auto end = base + 2 * last;",
                "for (auto i = base + 2 * first; i < end; i += 2) {",
                "    const auto word = value_readers_entry(i);",
                "    activateWord(word, static_cast<std::uint64_t>(value_readers_entry(i + 1)));",
                "}"
            });
        } else {
            addFunction(model.functions, "void", "activateValue",
                        "std::size_t value, std::uint64_t changedMask" + byteParameters, {
                "const auto end = value_readers_offset(value + 1);",
                "for (auto i = value_readers_offset(value); i < end; i += 2) {",
                "    const auto word = value_readers_entry(i);",
                "    " + updateForward("word", "changedMask & static_cast<std::uint64_t>(value_readers_entry(i + 1))"),
                "}"
            });
        }
        if (tables.backwardValues) {
            const auto flag = continuationFlag(activity);
            addMaskRows(model, "backward_value_readers", *tables.backwardValues);
            addFunction(model.functions, "bool", "activateBackwardValue", "std::size_t value" + byteParameters, {
                "bool " + flag + " = false;",
                "const auto end = backward_value_readers_offset(value + 1);",
                "for (auto i = backward_value_readers_offset(value); i < end; i += 3) {",
                "    const auto word = backward_value_readers_entry(i);",
                "    const auto mask = static_cast<std::uint64_t>(backward_value_readers_entry(i + 1));",
                "    const auto backward = static_cast<std::uint64_t>(backward_value_readers_entry(i + 2));",
                "    " + flag + " |= " + updateBackward("mask", "backward"),
                "}",
                "return " + flag + ";"
            });
        }
    }
    if (const auto table = plan::planStateActivityTable(activity, shardSize)) {
        if (activity.eventTwoLayer) {
            const auto lookup = activity.topWordMask.size() <= shardSize ? plan::ActivityTable::Lookup::Direct :
                                                                         plan::ActivityTable::Lookup::Sharded;
            addTable(model, "top_activity_mask",
                     {{activity.topWordMask.begin(), activity.topWordMask.end()}, shardSize, lookup});
        }
        addTable(model, "state_activity_entry", *table);
        addFunction(model.functions, "void", "activateState",
                    "std::size_t begin, std::size_t end, std::size_t writerWord, std::uint64_t keepMask" + byteParameters, {
            "for (auto i = begin; i < end; i += 2) {",
            "    const auto word = state_activity_entry(i);",
            "    const auto mask = static_cast<std::uint64_t>(state_activity_entry(i + 1));",
            "    " + updateForward("word", "mask & (word == writerWord ? keepMask : ~std::uint64_t{0})"),
            "}"
        });
        const auto flag = continuationFlag(activity);
        const std::string earlierMask = activity.eventTwoLayer
            ? "static_cast<std::uint64_t>(top_activity_mask(word))" : "~std::uint64_t{0}";
        if (activity.preciseRoundContinuation) addFunction(model.functions, "bool", "activateBackwardState",
                    "std::size_t begin, std::size_t end, std::size_t backwardEnd, "
                    "std::size_t writerWord, std::uint64_t writerBackward, std::uint64_t keepMask" + byteParameters, {
            "bool " + flag + " = false;",
            "auto i = begin;",
            "for (; i < backwardEnd; i += 2) {",
            "    const auto word = state_activity_entry(i);",
            "    const auto mask = static_cast<std::uint64_t>(state_activity_entry(i + 1));",
            "    const bool sameWord = word == writerWord;",
            activity.gsimByteDispatch
                ? "    " + flag + " |= " + updateBackward("mask & (sameWord ? keepMask : ~std::uint64_t{0})",
                                                           "sameWord ? writerBackward : " + earlierMask)
                : "    " + flag + " |= activateBackward(word, mask & (sameWord ? keepMask : ~std::uint64_t{0}),\n"
                  "                                sameWord ? writerBackward : " + earlierMask + ");",
            "}",
            "for (; i < end; i += 2) {",
            "    const auto word = state_activity_entry(i);",
            "    const auto mask = static_cast<std::uint64_t>(state_activity_entry(i + 1));",
            "    " + updateForward("word", "mask & (word == writerWord ? keepMask : ~std::uint64_t{0})"),
            "}",
            "return " + flag + ";"
        });
    }
}

namespace {

std::string computeFrame(partition::NodeId node)
{
    return "GRHFrame_" + std::to_string(node);
}

bool usesVariable(const auto& statements, std::string_view name)
{
    return std::ranges::any_of(statements, [name](const auto& statement) {
        return statement.code.find(name) != std::string::npos;
    });
}

using skeleton_detail::ByteLine;

// LLVM 22 SLP can build cyclic shuffles for long OR chains of i16 comparisons.
// Keep stores in place and reduce the differing bits before forming the wakeup bit.
void reduceConstantChanges(Shape& shape, partition::NodeId node, std::size_t slot)
{
    const auto& groups = shape.activity.nodePublications[node].groups;
    for (std::size_t i = 0; i < groups.size(); ++i) {
        const auto& group = groups[i];
        if (group.target.state || group.operations.size() < 16) continue;
        const auto flag = ActivityPlan::changeName(slot, i);
        const auto marker = flag + " |= static_cast<std::uint8_t>(next != ";
        const auto diff = "grh_diff_" + std::to_string(slot) + "_" + std::to_string(i);
        struct Update {
            std::string* code;
            std::size_t begin;
            std::size_t end;
        };
        std::vector<Update> updates;
        for (auto& statement : shape.nodes[node]) {
            ByteLine line{statement.code};
            if (!line.take("{\nauto next = static_cast<std::uint16_t>(0x")) continue;
            std::uint16_t value;
            const auto digits = line.rest.data();
            const auto parsed = std::from_chars(digits, digits + line.rest.size(), value, 16);
            if (parsed.ec != std::errc{}) continue;
            line.rest.remove_prefix(parsed.ptr - digits);
            if (!line.take("ULL);\n")) continue;
            const auto begin = statement.code.size() - line.rest.size();
            std::size_t pool, cell;
            if (!line.take(marker) || !line.take("grh_storage_") || !line.number(pool) || !line.take("[") ||
                !line.number(cell) || !line.take("]")) continue;
            if (line.rest != ");\ngrh_storage_" + std::to_string(pool) + "[" + std::to_string(cell) +
                             "] = next;\n}\n") continue;
            updates.push_back({&statement.code, begin, statement.code.size() - line.rest.size()});
        }
        if (updates.size() != group.operations.size()) continue;
        shape.nodePrologues[node] += "std::uint16_t " + diff + " = 0;\n";
        for (const auto& [code, begin, end] : updates) {
            code->erase(end, 1); // Closing parenthesis of the comparison cast.
            code->replace(begin, marker.size(), diff + " |= next ^ ");
        }
        shape.nodeEpilogues[node].insert(0, flag + " = " + diff + " != 0;\n");
    }
}

void compactBytePublications(const core::Graph& graph, const partition::Node& node,
                             const ActivityPlan::NodePublications& plan, std::span<Statement> statements,
                             std::size_t slot)
{
    if (plan.groups.size() != 1 || !node.decodeFamilies.empty()) return;
    const auto& group = plan.groups.front();
    const auto count = group.operations.size();
    if (group.target.state || count < 4 || count > 64) return;
    for (const auto operation : node.members) {
        if (!partition::isRead(graph.opKind(operation)) && operationEffect(graph, operation) != core::OpEffect::Pure)
            return;
    }
    const auto flag = ActivityPlan::changeName(slot, 0);
    constexpr std::string_view prefix = "{\nauto next = ";
    const auto marker = ";\n" + flag + " |= static_cast<std::uint8_t>(next != grh_storage_";
    struct Store {
        std::string* code;
        std::string_view value;
    };
    std::vector<Store> stores;
    std::size_t pool = 0, base = 0;
    for (auto& statement : statements) {
        auto& code = statement.code;
        if (std::ranges::count(code, '{') != std::ranges::count(code, '}')) return;
        const auto end = code.find(marker);
        if (end == code.npos) continue;
        if (!code.starts_with(prefix) || end < prefix.size() ||
            stores.size() >= count || group.operations[stores.size()] != statement.operation) return;
        const auto results = graph.opResults(statement.operation);
        if (results.size() != 1) return;
        const auto type = graph.valueLogicalType(results.front());
        if (type.kind != core::ValueType::Logic || type.width < 1 || type.width > 8 ||
            !type.shape.empty() || type.domain != core::LogicDomain::TwoState) return;
        ByteLine address{std::string_view(code).substr(end + marker.size())};
        std::size_t field, cell;
        if (!address.number(field) || !address.take("[") || !address.number(cell) ||
            address.rest != "]);\ngrh_storage_" + std::to_string(field) + "[" + std::to_string(cell) +
                            "] = next;\n}\n") return;
        if (stores.empty()) {
            pool = field;
            base = cell;
        }
        if (field != pool || cell != base + stores.size()) return;
        stores.push_back({&code, std::string_view(code).substr(prefix.size(), end - prefix.size())});
    }
    if (stores.size() != count) return;
    const auto array = "grh_storage_" + std::to_string(pool);
    std::size_t references = 0;
    for (const auto& statement : statements) {
        std::string_view code = statement.code;
        for (auto pos = code.find(array); pos != code.npos; pos = code.find(array, pos + array.size())) {
            ByteLine access{code.substr(pos + array.size())};
            if (!access.rest.empty() && std::isdigit(static_cast<unsigned char>(access.rest.front()))) continue;
            std::size_t cell;
            if ((pos && code[pos - 1] == '&') || !access.take("[") || !access.number(cell) || !access.take("]"))
                return;
            references += cell >= base && cell - base < count;
        }
    }
    if (references != 2 * count) return;
    for (std::size_t index = 0; index < count; ++index)
        *stores[index].code = "grh_bulk_values[" + std::to_string(index) + "] = " +
                              std::string(stores[index].value) + ";\n";
    stores.front().code->insert(0, "std::uint8_t grh_bulk_values[" + std::to_string(count) + "];\n");
    const auto target = "&" + array + "[" + std::to_string(base) + "]";
    const auto arguments = "(" + target + ", grh_bulk_values, sizeof(grh_bulk_values))";
    *stores.back().code += flag + " |= static_cast<std::uint8_t>(std::memcmp" + arguments + " != 0);\n" +
                           "std::memcpy" + arguments + ";\n";
}

void compactMaskedOrs(std::span<Statement> statements)
{
    constexpr std::size_t minimum = 16;
    constexpr std::string_view mask = " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>((grh_storage_";
    constexpr std::string_view lowBit = " = static_cast<std::uint8_t>(((grh_storage_";
    constexpr std::string_view bitAnd = " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_";
    if (statements.size() < minimum * 2 || !std::ranges::any_of(statements, [&](const auto& statement) {
            return statement.code.find(mask) != std::string::npos || statement.code.find(lowBit) != std::string::npos ||
                   statement.code.find(bitAnd) != std::string::npos;
        })) return;
    enum class Mode { Mask, LowBit, BitAnd };
    struct Lane {
        std::size_t position = partition::noNode;
        std::size_t pool = 0, enable = 0, field = 0, data = 0;
        Mode mode = Mode::Mask;
        bool follows(const Lane& other) const
        {
            return position == other.position + 1 && mode == other.mode && pool == other.pool && enable == other.enable + 1 &&
                   field == other.field && data == other.data + 1;
        }
    };
    struct Local {
        Lane lane;
        std::size_t references = 0;
        bool remove = false;
    };
    std::unordered_map<std::size_t, Local> locals;
    auto& declarations = statements.front().code;
    const auto declaration = [](ByteLine line, std::size_t& result) {
        return line.take("std::uint8_t ") && line.local(result) && line.rest == "{};";
    };
    const auto eachLine = [&](const auto& visit) {
        std::string_view text = declarations;
        while (!text.empty()) {
            const auto end = text.find('\n');
            visit(text.substr(0, end));
            if (end == text.npos) break;
            text.remove_prefix(end + 1);
        }
    };
    eachLine([&](std::string_view line) {
        std::size_t result;
        if (declaration({line}, result)) locals.try_emplace(result);
    });
    if (locals.size() < minimum * 2) return;
    for (std::size_t index = 0; index < statements.size(); ++index) {
        const auto& code = statements[index].code;
        std::size_t result;
        for (std::size_t pos = 0; (pos = code.find("grh_l_", pos)) != code.npos; pos += 6) {
            if (!ByteLine{std::string_view(code).substr(pos)}.local(result)) continue;
            if (auto found = locals.find(result); found != locals.end()) ++found->second.references;
        }
        ByteLine line{code};
        Lane lane{index};
        if (!line.local(result) || !locals.contains(result)) continue;
        if (line.take(lowBit)) lane.mode = Mode::LowBit;
        else if (line.take(bitAnd)) lane.mode = Mode::BitAnd;
        else if (!line.take(mask)) continue;
        const auto dataPrefix = lane.mode == Mode::LowBit ? "] != 0) & frame.grh_locals_" :
            lane.mode == Mode::BitAnd ? "]) & static_cast<std::uint32_t>(frame.grh_locals_" :
                                        "] != 0))) & static_cast<std::uint32_t>(frame.grh_locals_";
        if (line.number(lane.pool) && line.take("[") && line.number(lane.enable) && line.take(dataPrefix) &&
            line.number(lane.field) && line.take("[") && line.number(lane.data) &&
            line.rest == (lane.mode == Mode::LowBit ? "]));\n" : "])));\n"))
            locals.at(result).lane = lane;
    }
    struct Link {
        std::size_t position, result, left, right;
    };
    std::vector<Link> chain;
    bool changed = false;
    const auto name = [](std::size_t index) { return "grh_l_" + std::to_string(index); };
    const auto flush = [&] {
        if (chain.size() >= minimum) {
            const auto& first = chain.front();
            const auto& last = chain.back();
            const auto& lane = locals.at(first.right).lane;
            statements[lane.position].code = name(first.right) + " = grh_runtime::maskedOrBytes<" +
                std::to_string(chain.size()) + (lane.mode == Mode::BitAnd ? ", true" : "") +
                ">(&grh_storage_" + std::to_string(lane.pool) + "[" +
                std::to_string(lane.enable) + "], &frame.grh_locals_" + std::to_string(lane.field) + "[" +
                std::to_string(lane.data) + "])" + (lane.mode == Mode::LowBit ? " & 1U;\n" : ";\n");
            for (const auto& link : chain) {
                if (link.position != first.position) {
                    auto& term = locals.at(link.right);
                    term.remove = true;
                    statements[term.lane.position].code.clear();
                }
                if (link.position != last.position) {
                    locals.at(link.result).remove = true;
                    statements[link.position].code.clear();
                }
            }
            statements[last.position].code = name(last.result) + " = static_cast<std::uint8_t>(" +
                name(first.left) + " | " + name(first.right) + ");\n";
            changed = true;
        }
        chain.clear();
    };
    for (std::size_t index = 1; index < statements.size(); ++index) {
        ByteLine line{statements[index].code};
        Link link{index};
        if (!line.local(link.result) || !line.take(" = static_cast<std::uint8_t>((static_cast<std::uint32_t>(") ||
            !line.local(link.left) || !line.take(") | static_cast<std::uint32_t>(") || !line.local(link.right) ||
            line.rest != ")));\n" || !locals.contains(link.result) || !locals.contains(link.right) ||
            locals.at(link.right).references != 3 || locals.at(link.right).lane.position >= index) {
            flush();
            continue;
        }
        if (!chain.empty() && (chain.back().result != link.left || locals.at(link.left).references != 3 ||
            !locals.at(link.right).lane.follows(locals.at(chain.back().right).lane)))
            flush();
        chain.push_back(link);
    }
    flush();
    if (!changed) return;
    std::string retained;
    eachLine([&](std::string_view line) {
        std::size_t result;
        if (declaration({line}, result) && locals.at(result).remove) return;
        retained += line;
        retained += '\n';
    });
    declarations = std::move(retained);
}

// After shape verification, redirect the statements emitted by accumulate().
// Only match the generated lines, never the contents of a task string literal.
void localizeActivity(std::span<Statement> statements, Code& code, bool dynamicCounts, bool provenance,
                      const Origin& origin, const std::unordered_set<std::string>& byteMasks)
{
    constexpr std::string_view prefix = "frame.grh_";
    constexpr std::string_view attempt = "grh_count_attempts_ += __builtin_popcountll(";
    std::map<std::string, std::string> masks;
    if (!provenance && !dynamicCounts) compactMaskedOrs(statements);
    for (auto& statement : statements) {
        auto& text = statement.code;
        std::size_t pos = 0;
        while ((pos = text.find(prefix, pos)) != std::string::npos) {
            const auto start = pos;
            pos += prefix.size();
            const auto suffix = std::string_view(text).substr(pos);
            const bool change = suffix.starts_with("chg_");
            if (!change && !suffix.starts_with("active_mask_")) continue;
            const auto end = text.find_first_not_of("0123456789_", pos + (change ? 4 : 12));
            if (end == std::string::npos) break;
            const auto line = text.rfind('\n', start) + 1;
            const auto before = std::string_view(text).substr(line, start - line);
            const auto after = std::string_view(text).substr(end);
            if (!(before.empty() && after.starts_with(" |= ")) &&
                !(dynamicCounts && before == attempt && after.starts_with(" & "))) continue;
            const auto field = text.substr(start, end - start);
            auto [it, added] = masks.try_emplace(field, "grh_seg_" + text.substr(pos, end - pos));
            // Duplicate-attempt accounting also observes earlier segments.
            if (added) {
                const auto type = byteMasks.contains(field) ? "std::uint8_t " : "std::uint64_t ";
                code.emplace_back(type + it->second + " = " + (dynamicCounts ? field : "0") + ";", origin);
            }
            // Wide OR reductions avoid scalar extraction of individual vector predicate bits.
            constexpr std::string_view cast = " |= static_cast<std::uint8_t>";
            if (change && after.starts_with(cast))
                text.replace(end, cast.size(), " |= static_cast<std::uint64_t>");
            text.replace(start, end - start, it->second);
            pos = start + it->second.size();
        }
    }
    for (auto& statement : statements)
        if (!statement.code.empty()) code.push_back(takeStatement(statement, provenance, origin));
    for (const auto& [field, local] : masks) {
        const auto bits = local.starts_with("grh_seg_chg_") ?
            "static_cast<std::uint8_t>(" + local + " != 0)" : local;
        code.emplace_back(field + " |= " + bits + ";", origin);
    }
}

Code takeComputeBody(std::vector<ModelFunction>& functions, Shape& shape, partition::NodeId node,
                     bool dynamicCounts, std::size_t maxOps, bool provenance, const Origin& fallback)
{
    Code body;
    if (dynamicCounts) {
        body.emplace_back("++grh_count_exec_[" + std::to_string(node) + "];", fallback);
        body.emplace_back("bool grh_count_changed = false;", fallback);
    }
    auto& prologue = shape.nodePrologues.at(node);
    auto& epilogue = shape.nodeEpilogues.at(node);
    if (!prologue.empty()) body.emplace_back(std::move(prologue), fallback);
    auto& statements = shape.nodes.at(node);
    const auto& segments = shape.nodeSegments.at(node);
    if (segments.ends.empty()) {
        const auto guard = shape.privateWrites.find(node);
        const auto flush = guard == shape.privateWrites.end() ? partition::noNode : guard->second.flushBeforeClose;
        for (std::size_t index = 0; index < statements.size(); ++index) {
            if (index == flush && !epilogue.empty()) {
                body.emplace_back(std::move(epilogue), fallback);
                epilogue.clear();
            }
            body.push_back(takeStatement(statements[index], provenance, fallback));
        }
    } else {
        std::unordered_set<std::string> byteMasks;
        if (shape.activity.byteDispatch()) {
            for (const auto& word : shape.activity.nodePublications.at(node).words)
                if (shape.activity.byteAccumulator(word))
                    byteMasks.insert("frame.grh_active_mask_" + std::to_string(shape.activity.slots[node]) +
                                     "_" + std::to_string(word.word));
        }
        const auto name = "compute_node_" + std::to_string(node) + "_segment";
        std::string arguments, parameters;
        const auto parameter = [&](std::string type, std::string variable) {
            if (!arguments.empty()) {
                arguments += ", ";
                parameters += ", ";
            }
            arguments += variable;
            if (type.ends_with('&')) type += " __restrict__";
            parameters += std::move(type) + " " + variable;
        };
        if (!shape.activity.gsimByteDispatch || usesVariable(statements, "again"))
            parameter("[[maybe_unused]] bool&", continuationFlag(shape.activity));
        if (shape.activity.gsimByteDispatch) {
            if (usesVariable(statements, "pendingByte")) {
                parameter("[[maybe_unused]] std::uint8_t&", "pendingByte");
                parameter("[[maybe_unused]] std::uint8_t", "eligibleByte");
            }
        } else if (shape.activity.activityWordRegisters) {
            parameter("[[maybe_unused]] std::uint64_t&", "activeWord");
        }
        if (dynamicCounts) parameter("[[maybe_unused]] bool&", "grh_count_changed");
        if (segments.taskEnableBoundary) {
            const auto& enable = shape.boundarySlots.at(*segments.taskEnableBoundary);
            body.emplace_back("if (__builtin_expect(" + shape_detail::condition(enable) + ", 0)) {", fallback);
        }
        if (!segments.fields.empty()) {
            const auto type = computeFrame(node);
            body.emplace_back(type + " frame;", fallback);
            parameter(type + "&", "frame");
        }
        Code calls;
        std::size_t begin = 0;
        for (const auto end : segments.ends) {
            const auto segment = calls.size();
            const auto helper = name + "_" + std::to_string(segment);
            Code code;
            code.reserve(end - begin);
            localizeActivity(std::span(statements).subspan(begin, end - begin), code, dynamicCounts, provenance, fallback, byteMasks);
            begin = end;
            addFunction(functions, "[[gnu::noinline]] void", helper, parameters, std::move(code),
                        false, {}, {}, fallback);
            auto call = helper + "(" + arguments + ");";
            if (!segments.callGuards.empty() && !segments.callGuards[segment].empty())
                call = "if (" + segments.callGuards[segment] + ") " + call;
            calls.emplace_back(std::move(call), fallback);
        }
        // Keep dispatchers small even when the operation budget allows
        // hundreds of leaf calls for one box.
        const auto callBudget = shape.activity.eventTwoLayer ? std::min<std::size_t>(maxOps, 64) : maxOps;
        calls = splitBody(functions, name, parameters, arguments, "", std::move(calls), callBudget);
        body.insert(body.end(), std::make_move_iterator(calls.begin()), std::make_move_iterator(calls.end()));
        if (segments.taskEnableBoundary) body.emplace_back("}", fallback);
    }
    statements = {};
    if (provenance && shape.activity.eventTwoLayer && node < shape.activity.nodePublications.size()) {
        const auto& plan = shape.activity.nodePublications[node];
        std::size_t offset = 0;
        for (std::size_t i = 0; i < plan.groups.size(); ++i) {
            const auto& ops = plan.groups[i].operations;
            auto code = shape.activity.flushChange(plan, shape.activity.slots[node], i,
                                                  segments.ends.empty() ? "" : "frame.");
            offset += code.size();
            body.emplace_back(std::move(code), makeOrigin(true, ops.front(), {ops.begin() + 1, ops.end()}, node));
        }
        epilogue.erase(0, offset);
    }
    if (!epilogue.empty()) body.emplace_back(std::move(epilogue), fallback);
    if (dynamicCounts)
        body.emplace_back("grh_count_changed_[" + std::to_string(node) + "] += grh_count_changed;", fallback);
    return body;
}

void appendSetBitDispatch(Code& body, std::span<Code> slots, std::size_t first = 0)
{
    if (slots.size() == 1) {
        auto& selected = slots.front();
        body.insert(body.end(), std::make_move_iterator(selected.begin()),
                    std::make_move_iterator(selected.end()));
        return;
    }
    const auto half = slots.size() / 2;
    body.emplace_back("    if (bit < " + std::to_string(first + half) + ") {");
    appendSetBitDispatch(body, slots.first(half), first);
    body.emplace_back("    } else {");
    appendSetBitDispatch(body, slots.subspan(half), first + half);
    body.emplace_back("    }");
}

void addLegacyComputeWord(std::vector<ModelFunction>& code, std::span<const partition::NodeId> nodes,
                          Shape& shape, const std::string& active, const std::string& name,
                          bool inlineLimits, std::size_t maxOps, const partition::Schedule& schedule,
                          bool provenance, ActivityWordDispatch dispatch)
{
    const auto flag = continuationFlag(shape.activity);
    const bool directDispatch = dispatch == ActivityWordDispatch::Direct;
    const bool setBits = dispatch == ActivityWordDispatch::SetBits;
    std::vector<Code> slots(setBits ? nodes.size() : 0);
    Code body;
    if (!directDispatch) {
        body = {
            "while (const auto pending = " + active + " & remaining) {",
            "    const auto bit = __builtin_ctzll(pending);",
            "    const auto selected = std::uint64_t{1} << bit;",
            "    " + active + " &= ~selected;",
            // Activations at or before this slot survive for the next round.
            // Re-read active_ to observe forward activations in this word.
            "    remaining &= ~(selected | (selected - 1));"
        };
        if (shape.activity.perfCounters) body.push_back("    ++perf_.computeBatchExecCount;");
        if (!setBits) body.push_back("    switch (bit) {");
    }
    plan::InlineBudget inlineBudget(inlineLimits);
    for (std::size_t bit = 0; bit < nodes.size(); ++bit) {
        const auto node = nodes[bit];
        const auto small = plan::isSmallComputeNode(shape, node, inlineLimits);
        auto origin = nodeOrigin(schedule, node, provenance);
        auto local = takeComputeBody(code, shape, node, shape.activity.dynamicCounts, maxOps,
                                     provenance, origin);
        const auto label = "    case " + std::to_string(bit) + ": ";
        const bool inlineBody = small && inlineBudget.fits(local);
        auto& statements = setBits ? slots[bit] : body;
        if (directDispatch) {
            // Forward activations are visible to the next test of the live word.
            const auto selected = wordMask(std::uint64_t{1} << bit);
            body.emplace_back("if (" + active + " & remaining & " + selected + ") {", origin);
            body.emplace_back("    " + active + " &= ~" + selected + ";", origin);
            if (shape.activity.perfCounters)
                body.emplace_back("    ++perf_.computeBatchExecCount;", origin);
        } else if (!setBits && inlineBody) {
            body.emplace_back(label + "{", origin);
        }
        if (inlineBody) {
            statements.insert(statements.end(), std::make_move_iterator(local.begin()),
                              std::make_move_iterator(local.end()));
            if (!directDispatch && !setBits) body.emplace_back("        break;", origin);
        } else {
            const auto leaf = "compute_node_" + std::to_string(node);
            addFunction(code, "[[gnu::noinline]] void", leaf, "bool& " + flag, std::move(local),
                        false, {}, {}, origin);
            statements.emplace_back(directDispatch || setBits ? "    " + leaf + "(" + flag + ");"
                                                              : label + leaf + "(" + flag + "); break;", origin);
        }
        if (directDispatch || (!setBits && inlineBody))
            body.emplace_back(directDispatch ? "}" : "    }", origin);
    }
    if (!directDispatch) {
        if (setBits)
            appendSetBitDispatch(body, slots);
        else
            body.push_back("    }");
        body.push_back("}");
    }
    addFunction(code, "void", name, "std::uint64_t remaining, bool& " + flag, std::move(body));
}

void addSwitchComputeWord(std::vector<ModelFunction>& code, std::span<const partition::NodeId> nodes,
                          Shape& shape, const std::string& active, const std::string& name,
                          bool gated, bool inlineLimits, std::size_t maxOps,
                          const partition::Schedule& schedule, bool provenance, ActivityWordDispatch dispatchMode)
{
    const auto flag = continuationFlag(shape.activity);
    const bool directDispatch = dispatchMode == ActivityWordDispatch::Direct;
    const bool setBits = dispatchMode == ActivityWordDispatch::SetBits;
    std::vector<Code> slots(setBits ? nodes.size() : 0);
    const auto activeAlias = "[[maybe_unused]] auto& activeWord = " + active + ";";
    Code body{
        "bool " + flag + " = false;",
        "auto activeWord = " + (gated ? active : "pending") + ";"
    };
    if (!directDispatch) {
        body.push_back("do {");
        if (!setBits)
            body.push_back("    switch (__builtin_ctzll(pending)) {");
        else if (nodes.size() > 1)
            body.push_back("    const auto bit = __builtin_ctzll(pending);");
    }
    plan::InlineBudget inlineBudget(inlineLimits);
    for (std::size_t bit = 0; bit < nodes.size(); ++bit) {
        const auto node = nodes[bit];
        const auto small = plan::isSmallComputeNode(shape, node, inlineLimits);
        auto origin = nodeOrigin(schedule, node, provenance);
        auto local = takeComputeBody(code, shape, node, false, maxOps, provenance, origin);
        auto& statements = setBits ? slots[bit] : body;
        const auto dispatch = [&](std::string line) { statements.emplace_back(std::move(line), origin); };
        const auto localShape = plan::planLocalComputeBody(shape, node, small, local, inlineBudget);
        const auto selected = std::uint64_t{1} << bit;
        // Each test reads the current word so forward activations can run in this scan.
        // A slot is visited once, leaving reactivations of earlier slots pending.
        if (!setBits) {
            dispatch(directDispatch
                ? "if (activeWord & " + wordMask(selected) + (gated ? " & eligible" : "") + ") {"
                : "    case " + std::to_string(bit) + ": {");
        }
        dispatch("        activeWord &= ~" + wordMask(selected) + ";");
        if (shape.activity.perfCounters) dispatch("        ++perf_.computeBatchExecCount;");
        if (localShape.sharedActivity) dispatch("        " + active + " = activeWord;");

        if (localShape.inlineBody) {
            if (localShape.sharedActivity) {
                dispatch("        {");
                dispatch("        " + activeAlias);
            }
            statements.insert(statements.end(), std::make_move_iterator(local.begin()),
                              std::make_move_iterator(local.end()));
            if (localShape.sharedActivity) dispatch("        }");
        } else {
            const auto leaf = "compute_node_" + std::to_string(node);
            local.insert(local.begin(), "bool " + flag + " = false;");
            if (localShape.sharedActivity) {
                local.insert(local.begin(), activeAlias);
                local.push_back("return " + flag + ";");
                addFunction(code, "[[gnu::noinline]] bool", leaf, "", std::move(local),
                            false, {}, {}, origin);
                dispatch("        " + flag + " |= " + leaf + "();");
            } else {
                local.push_back("return {activeWord, " + flag + "};");
                addFunction(code, "[[gnu::noinline]] std::pair<std::uint64_t, bool>", leaf,
                            "std::uint64_t activeWord", std::move(local), false, {}, {}, origin);
                dispatch("        const auto result = " + leaf + "(activeWord);");
                dispatch("        activeWord = result.first;");
                dispatch("        " + flag + " |= result.second;");
            }
        }
        if (localShape.sharedActivity) dispatch("        activeWord = " + active + ";");
        if (!directDispatch) {
            // Activations through this slot remain pending for the next round.
            const auto later = ~(selected | (selected - 1));
            dispatch("        pending = " + (later == 0 ? std::string("0") :
                "activeWord & " + wordMask(later) + (gated ? " & eligible" : "")) + ";");
            if (!setBits) dispatch("        break;");
        }
        if (!setBits) dispatch(directDispatch ? "}" : "    }");
    }
    if (!directDispatch) {
        if (setBits) {
            appendSetBitDispatch(body, slots);
        } else {
            body.push_back("    default: __builtin_unreachable();");
            body.push_back("    }");
        }
        body.push_back("} while (pending != 0);");
    }
    body.push_back(active + " = activeWord;");
    body.push_back("return " + flag + ";");
    std::string parameters = "std::uint64_t pending";
    if (gated) {
        if (directDispatch) parameters.insert(0, "[[maybe_unused]] ");
        parameters += ", std::uint64_t eligible";
    }
    addFunction(code, "bool", name, std::move(parameters), std::move(body));
}

void addStraightComputeWord(std::vector<ModelFunction>& code, std::span<const partition::NodeId> nodes,
                            Shape& shape, const std::string& active, const std::string& name,
                            bool dynamicCounts, std::size_t maxOps, const partition::Schedule& schedule,
                            bool provenance)
{
    const auto flag = continuationFlag(shape.activity);
    const auto parameters = "[[maybe_unused]] std::uint64_t eligible, bool& " + flag;
    const auto appendIndented = [provenance](ModelStatement& out, const ModelStatement& statement) {
        const auto begin = provenance ? static_cast<std::size_t>(std::ranges::count(out.code, '\n')) : 0;
        if (provenance && statement.origin) out.sites.push_back({begin, statement.origin});
        for (const auto& site : statement.sites) out.sites.push_back({begin + site.line, site.origin});
        std::string_view text = statement.code;
        while (!text.empty()) {
            const auto newline = text.find('\n');
            out.code += "    ";
            out.code.append(text.substr(0, newline));
            out.code += '\n';
            if (newline == std::string_view::npos) break;
            text.remove_prefix(newline + 1);
        }
    };

    std::vector<plan::StraightPart> parts(1);
    Code groups;
    const auto test = [&](std::uint64_t mask, bool gated) {
        return "if (" + active + (gated ? " & eligible & " : " & ") + wordMask(mask) + ")";
    };
    for (std::size_t groupBegin = 0; groupBegin < nodes.size();) {
        const auto groupEnd = plan::straightGroupEnd(groupBegin, nodes.size());
        plan::StraightGroup group;
        ModelStatement groupBody{"\n"};
        // Each guard reads the current word. Once a slot is passed, a
        // reactivation of that slot survives until the next scan.
        for (std::size_t bit = groupBegin; bit < groupEnd; ++bit) {
            const auto node = nodes[bit];
            const auto selected = std::uint64_t{1} << bit;
            const bool gated = plan::planStraightBit(group, shape, node, bit);
            const auto small = plan::isSmallComputeNode(shape, node);
            auto origin = nodeOrigin(schedule, node, provenance);
            auto local = takeComputeBody(code, shape, node, dynamicCounts, maxOps, provenance, origin);
            if (shape.activity.activityWordRegisters)
                local.insert(local.begin(), "[[maybe_unused]] auto& activeWord = " + active + ";");

            ModelStatement inlineBody;
            if (small) {
                for (const auto& statement : local) appendIndented(inlineBody, statement);
            }
            ModelStatement bitBody{test(selected, gated) + " {\n" +
                "    " + active + " &= ~" + wordMask(selected) + ";\n", origin};
            if (shape.activity.perfCounters) bitBody.code += "    ++perf_.computeBatchExecCount;\n";
            if (small && plan::fitsStraightInline(inlineBody.code.size())) {
                const auto base = provenance ? std::ranges::count(bitBody.code, '\n') : 0;
                for (auto& site : inlineBody.sites) {
                    site.line += base;
                    bitBody.sites.push_back(std::move(site));
                }
                bitBody.code += inlineBody.code;
            } else {
                const auto leaf = "compute_node_" + std::to_string(node);
                addFunction(code, "[[gnu::noinline]] void", leaf, "bool& " + flag, std::move(local),
                            false, {}, {}, origin);
                bitBody.code += "    " + leaf + "(" + flag + ");\n";
            }
            bitBody.code += '}';
            appendIndented(groupBody, bitBody);
        }
        groupBody.code.replace(0, groupBody.code.find('\n'), test(group.mask, group.gated) + " {");
        groupBody.code += '}';
        plan::planStraightGroup(parts, group.mask, groupBody.code.size());
        groups.push_back(std::move(groupBody));
        groupBegin = groupEnd;
    }
    Code body;
    if (parts.size() == 1) {
        body = std::move(groups);
    } else {
        std::size_t begin = 0;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const auto& part = parts[i];
            const auto first = groups.begin() + begin;
            Code partGroups(std::make_move_iterator(first), std::make_move_iterator(groups.begin() + part.end));
            const auto partName = name + "_part_" + std::to_string(i);
            addFunction(code, "[[gnu::noinline]] void", partName, std::string(parameters), std::move(partGroups));
            body.push_back(test(part.mask, true) + "\n    " + partName + "(eligible, " + flag + ");");
            begin = part.end;
        }
    }
    addFunction(code, "void", name, std::string(parameters), std::move(body));
}

// Only the parent owns addressable state for its segment calls. The scan
// passes a snapshot by value and combines monotone continuation requests.
std::string addByteNode(std::vector<ModelFunction>& functions, partition::NodeId node, Code local,
                        const Origin& origin)
{
    const auto name = "compute_node_" + std::to_string(node);
    const bool pending = usesVariable(local, "pendingByte");
    const bool again = usesVariable(local, "again");
    const auto parameters = pending ? "std::uint8_t pendingByte, std::uint8_t eligibleByte" : "";
    const auto call = name + (pending ? "(pendingByte, eligibleByte)" : "()");
    std::string result = "void";
    std::string statement = call + ";";
    if (again) local.insert(local.begin(), "bool again = false;");
    if (pending && again) {
        result = "std::uint16_t";
        local.emplace_back("return pendingByte | (static_cast<unsigned>(again) << 8);");
        statement = "const auto update = " + call + ";\n"
                    "            pendingByte = static_cast<std::uint8_t>(update);\n"
                    "            again |= (update & 256U) != 0;";
    } else if (pending) {
        result = "std::uint8_t";
        local.emplace_back("return pendingByte;");
        statement = "pendingByte = " + statement;
    } else if (again) {
        result = "bool";
        local.emplace_back("return again;");
        statement = "again |= " + statement;
    }
    addFunction(functions, "[[gnu::noinline]] " + result, name, parameters, std::move(local), false, {}, {}, origin);
    return statement;
}

void addByteGuards(Code& groups, std::span<const std::string_view> gates, std::size_t begin,
                   std::size_t limit, bool dynamicCounts, bool allGated, bool uniformGate,
                   std::size_t firstSlot, std::size_t stopSlot)
{
    const auto wrap = [&](std::size_t first, std::size_t end, std::string condition, std::string_view tail) {
        groups[first].code.insert(0, "if (" + condition + ") {\n");
        for (auto& site : groups[first].sites) ++site.line;
        groups[end - 1].code += tail;
    };
    while (begin < limit) {
        const auto gate = gates[begin];
        auto end = begin + 1;
        while (end < limit && gates[end] == gate) ++end;
        // Only test a complete aligned word at entry to its first byte.
        // Reload each live byte after preceding publishers have executed.
        for (auto i = (begin + 7) / 8 * 8; i + 8 <= end; i += 8) {
            if (i * 8 < firstSlot || (i + 8) * 8 > stopSlot) continue;
            // Neither boundary may split a helper. A single full-word span already tests itself.
            if (groups[i].code.empty() || (i + 8 != end && groups[i + 8].code.empty()) ||
                !std::any_of(groups.begin() + i + 1, groups.begin() + i + 8,
                             [](const auto& s) { return !s.code.empty(); })) continue;
            wrap(i, i + 8, "__builtin_expect(hasActivity(" + std::to_string(i / 8) + "), 0)",
                 dynamicCounts ? "} else { grh_count_scanned_words_ += 8; }\n" : "}\n");
        }
        if (!gate.empty() && !uniformGate)
            wrap(begin, end, (allGated ? "(" : "has_event && (") + std::string(gate) + ")", "}\n");
        begin = end;
    }
}

// Parse only the integer positions allowed to vary in a Compute body.
// Index and literal placeholders are distinct, including in the grouping key.
struct SharedBody {
    struct Integer {
        std::uint64_t value;
        std::string spelling;
    };
    std::string key;
    std::vector<Integer> integers;
    bool usesAgain = false;
    bool usesPending = false;
    bool outlined = false;
    static constexpr char index = '\x1d', literal = '\x1e';
};

bool localIdentifier(std::string_view token)
{
    for (std::string_view prefix : {"grh_l_", "grh_load_", "grh_condition_", "grh_c_assembly_",
                                    "grh_active_mask_", "grh_chg_", "grh_diff_", "grh_next_", "grh_write_enabled_"}) {
        if (!token.starts_with(prefix)) continue;
        const auto suffix = token.substr(prefix.size());
        return !suffix.empty() && suffix.find_first_not_of("0123456789_") == suffix.npos;
    }
    return false;
}

// Only normalize the candidate copy. Unshared slots retain byteBits' direct shifts.
void normalizeByteBits(std::string& text)
{
    constexpr std::string_view cast = "static_cast<std::uint8_t>(";
    constexpr std::string_view shift = " << ";
    const auto digitChar = [](char c) { return c >= '0' && c <= '9'; };
    const auto identifier = [&](char c) {
        return digitChar(c) || c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    };
    for (std::size_t pos = 0; pos < text.size();) {
        const std::string_view src = text;
        if (!identifier(src[pos])) {
            ++pos;
            continue;
        }
        auto end = pos + 1;
        while (end < src.size() && identifier(src[end])) ++end;
        const auto bit = src.substr(pos, end - pos);
        // Unsegmented publication groups start at zero and only OR in
        // comparisons or 1U. Require the complete slot_group identifier.
        if (bit != "change_bit") {
            const auto split = bit.find('_', 8);
            if (!bit.starts_with("grh_chg_") || split == bit.npos || split <= 8 || split + 1 == bit.size() ||
                !std::ranges::all_of(bit.substr(8, split - 8), digitChar) ||
                !std::ranges::all_of(bit.substr(split + 1), digitChar)) {
                pos = end;
                continue;
            }
        }
        const auto mask = std::string(cast) + "-" + std::string(bit) + ") & ";
        const auto before = src.substr(0, pos);
        const auto after = src.substr(pos + bit.size());
        const auto digit = shift.size();
        if (before.ends_with(cast) && after.starts_with(shift) && after.size() >= digit + 2 &&
            after[digit] >= '1' && after[digit] <= '7' && after[digit + 1] == ')') {
            pos -= cast.size();
            const auto value = std::to_string(1U << (after[digit] - '0')) + "U";
            text.replace(pos, cast.size() + bit.size() + shift.size() + 2, mask + value);
            pos += mask.size() + value.size();
        } else if ((before.ends_with(", ") && after.starts_with(");")) ||
                   (before.ends_with("|= ") && (after.starts_with(';') || after.starts_with(" & "))) ||
                   (before.ends_with('(') && after.starts_with(" & ~"))) {
            text.replace(pos, bit.size(), mask + "1U");
            pos += mask.size() + 2;
        } else {
            pos += bit.size();
        }
    }
}

SharedBody parseSharedBody(const Code& local)
{
    std::string text;
    for (const auto& statement : local) {
        text += statement.code;
        text += '\n';
    }
    for (const auto excluded : {"compute_node_", "frame.",
            "grh_decode", "grh_value_changed_", "grh_state_changed_", "grh_task",
            "model_.", "std::string", "constexpr", "consteval", "grh_seg_",
            "grh_local_", "\"", "'", "has_event", "activeByte", "//", "/*", "\x1d", "\x1e"})
        if (text.find(excluded) != text.npos) return {};

    normalizeByteBits(text);
    std::unordered_map<std::string_view, std::size_t> locals;
    SharedBody body;
    body.key.reserve(text.size());
    const std::string_view src = text;
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto letter = [](char c) { return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    for (std::size_t i = 0; i < src.size();) {
        if (!letter(src[i]) && !digit(src[i])) {
            body.key += src[i++];
            continue;
        }
        const auto start = i++;
        while (i < src.size() && (digit(src[i]) || letter(src[i]))) ++i;
        auto token = src.substr(start, i - start);
        const auto before = src.substr(0, start);
        if (letter(token.front())) {
            if (!localIdentifier(token)) {
                if (token.starts_with("grh_condition_") || token.starts_with("grh_write_")) return {};
                if (token == "pendingByte" || token == "eligibleByte") body.usesPending = true;
                if (token == "again") body.usesAgain = true;
                body.key += token;
                continue;
            }
            const auto [it, inserted] = locals.try_emplace(token, locals.size());
            if (inserted && token.starts_with("grh_condition_") && !before.ends_with("const bool ")) return {};
            body.key += "grh_v" + std::to_string(it->second);
            continue;
        }
        if (i == src.size() || before.ends_with(".") || src[i] == '.') return {};
        const bool subscript = start >= 2 && before.ends_with("[") && src[i] == ']' &&
            !before.ends_with("grh_bulk_values[") &&
            (letter(src[start - 2]) || digit(src[start - 2]) || src[start - 2] == ']');
        const bool word = (before.ends_with("activateWord(") || before.ends_with("activateBackward(")) &&
                          src[i] == ',';
        // Keep template sizes and byte counts part of the structural key.
        const bool fixed = (before.ends_with('<') && src[i] == '>') || src.substr(i).starts_with(" * sizeof(");
        const bool literal = !fixed && token != "0x0ULL" && token != "0x1ULL" &&
                             (token.ends_with('U') || token.ends_with("ULL"));
        if (!literal && !subscript && !word) {
            body.key += token;
            continue;
        }
        auto digits = token;
        if (literal) digits.remove_suffix(token.ends_with('U') ? 1 : 3);
        const bool hex = literal && (digits.starts_with("0x") || digits.starts_with("0X"));
        if (hex) digits.remove_prefix(2);
        if (!hex && digits.size() > 1 && digits.front() == '0') return {};
        std::uint64_t value = 0;
        const auto end = digits.data() + digits.size();
        const auto parsed = std::from_chars(digits.data(), end, value, hex ? 16 : 10);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
        body.key += literal ? SharedBody::literal : SharedBody::index;
        body.integers.push_back({value, std::string(token)});
    }
    return body;
}

struct SharedCall {
    std::size_t group = partition::noNode;
    std::size_t row = 0;
    bool usesAgain = false;
    bool usesPending = false;
    std::size_t run = 1;
    unsigned sparseMask = 0, rowMap = 0;

    std::string dispatch(std::size_t bit, const std::string& filter = {}) const {
        const auto id = std::to_string(group);
        const auto params = "kSharedParams_" + id;
        std::string args;
        if (usesPending) args += ", pendingByte, eligibleByte";
        if (usesAgain) args += ", again";
        args += ");";
        if (sparseMask)
            return "        if (const unsigned grh_m = pendingByte & " + std::to_string(sparseMask) +
                   "U)\n            compute_shared_sparse_" + id + "(grh_m, " + std::to_string(rowMap) +
                   "U, " + params + " + " + std::to_string(row) + args;
        if (run == 1)
            return "            compute_shared_" + id + "(" + params + "[" + std::to_string(row) + "]" + args;

        const auto offset = std::to_string(bit) + "U";
        const auto rows = params + " + " + std::to_string(row);
        const auto helper = "compute_shared_mask_" + id + "(";
        const auto mask = (1U << run) - 1U;
        if (usesPending) {
            const auto bits = std::to_string(mask << bit) + "U";
            return "        if ((pendingByte & " + bits + ") != 0)\n            " +
                   helper + offset + ", " + bits + ", " + rows + args;
        }
        const auto selected = "(pendingByte >> " + offset + ") & " + std::to_string(mask) + "U";
        return "        if (const unsigned grh_m = " + selected +
               (filter.empty() ? "" : " & static_cast<unsigned>(" + filter + ")") +
               ")\n            " + helper + "grh_m, " + rows + args;
    }
};

struct SharedGroup {
    std::string code, table, declaration;
    std::vector<skeleton_detail::RowField> bounds;
    const Shape::PrivateWrites* controls = nullptr;
    bool single = false, masked = false, sparse = false, bytes = false;
    bool wideMask = false;
    bool pending = false, again = false;
};

std::vector<SharedCall> shareBodies(const Skeleton& model, const Shape& shape,
                                    std::span<const partition::NodeId> nodes, const std::vector<SharedBody>& bodies,
                                    std::vector<SharedGroup>& helpers, const std::vector<bool>& chainOrdered)
{
    std::vector<SharedCall> calls(bodies.size());
    // Never use an outlined pair to lower the threshold for inline sites.
    std::array<std::unordered_map<std::string_view, std::vector<std::size_t>>, 2> cohorts;
    for (std::size_t slot = 0; slot < bodies.size(); ++slot) {
        const auto& body = bodies[slot];
        if (!body.integers.empty() && body.key.size() >= (body.outlined ? 120 : 220))
            cohorts[body.outlined][body.key].push_back(slot);
    }
    std::size_t group = 0;
    for (std::size_t slot = 0; slot < bodies.size(); ++slot) {
        const auto& first = bodies[slot];
        const auto& pool = cohorts[first.outlined];
        const auto it = pool.find(first.key);
        if (it == pool.end() || it->second.front() != slot) continue;
        const auto length = first.key.size();
        const bool compact = !first.outlined && length < 360;
        const std::size_t minSites = first.outlined ? 2 : compact ? 16 : 6;
        if (it->second.size() < minSites || (compact && first.usesPending)) continue;
        std::span<const std::size_t> slots = it->second;
        std::vector<std::size_t> retained;
        if (!first.outlined && length < 1200) {
            const std::size_t perByte = compact ? 4 : 2;
            for (auto begin = slots.begin(); begin != slots.end();) {
                auto end = begin + 1;
                while (end != slots.end() && *end / 8 == *begin / 8) ++end;
                if (static_cast<std::size_t>(end - begin) >= perByte)
                    retained.insert(retained.end(), begin, end);
                begin = end;
            }
            if (retained.size() < minSites) continue;
            slots = retained;
        }
        const auto& proto = bodies[slots.front()];
        const std::size_t maxFields = proto.outlined ? (slots.size() >= 6 ? 384 : 96) :
            length >= 1200 ? (length >= 2400 ? 192 : 96) : compact ? 24 : (slots.size() >= 12 ? 64 : 48);
        struct Field {
            std::size_t column;
            unsigned bytes;
            bool subscript;
            std::uint64_t bias;
            std::uint64_t minimum, maximum;
        };
        const auto width = [](std::uint64_t value) {
            return value <= UINT8_MAX ? 1U : value <= UINT16_MAX ? 2U : value <= UINT32_MAX ? 4U : 8U;
        };
        std::vector<Field> fields;
        std::string code;
        std::size_t column = 0;
        for (const auto ch : proto.key) {
            if (ch != SharedBody::index && ch != SharedBody::literal) {
                code += ch;
                continue;
            }
            const auto c = column++;
            if (!chainOrdered.empty() && ch == SharedBody::index) {
                for (std::string_view suffix : {"Sync::orByte(active_[", "Sync::orBackwardByte(active_["}) {
                    if (!code.ends_with(suffix)) continue;
                    const auto start = code.size() - suffix.size();
                    if (start && (code[start - 1] == ':' ||
                                  std::isalnum(static_cast<unsigned char>(code[start - 1])) ||
                                  code[start - 1] == '_'))
                        break;
                    if (std::ranges::all_of(slots, [&](auto site) {
                            const auto b = bodies[site].integers[c].value;
                            return b < chainOrdered.size() &&
                                   (chainOrdered[b] ||
                                    (shape.activity.taskEnd[b * 8] == shape.activity.taskEnd[site] &&
                                     (b + 1) * 8 <= shape.activity.taskEnd[site]));
                        }))
                        code.replace(start, 4, "grh_runtime::Sync<false>");
                    break;
                }
            }
            const auto& original = proto.integers[c];
            bool wide = false;
            std::uint64_t minimum = original.value, maximum = original.value;
            for (const auto site : slots) {
                const auto& item = bodies[site].integers[c];
                minimum = std::min(minimum, item.value);
                maximum = std::max(maximum, item.value);
                wide |= item.spelling.ends_with("ULL") || item.value > UINT32_MAX;
            }
            if (minimum == maximum) {
                code += wide && !original.spelling.ends_with("ULL") ?
                    std::to_string(original.value) + "ULL" : original.spelling;
                continue;
            }
            const bool subscript = ch == SharedBody::index && code.ends_with('[');
            const auto match = std::ranges::find_if(fields, [&](const Field& field) {
                const auto base = proto.integers[field.column].value;
                const bool add = original.value >= base;
                const auto offset = add ? original.value - base : base - original.value;
                if (offset && (!subscript || !field.subscript || offset > INT32_MAX)) return false;
                return std::ranges::all_of(slots, [&](auto site) {
                    const auto& row = bodies[site].integers;
                    const auto value = row[c].value;
                    const auto source = row[field.column].value;
                    return add ? value >= source && value - source == offset :
                                 value < source && source - value == offset;
                });
            });
            const auto bias = subscript && width(maximum - minimum) < width(maximum) ? minimum : 0;
            const auto& field = match != fields.end() ? *match :
                fields.emplace_back(Field{c, width(maximum - bias), subscript, bias, minimum - bias, maximum - bias});
            if (fields.size() > maxFields) break;
            const auto type = ch == SharedBody::index ? "size_t" : wide ? "uint64_t" : "uint32_t";
            code += "static_cast<std::" + std::string(type) + ">(p.f" + std::to_string(field.column);
            if (field.bias) {
                // Fixed-offset aliases share the same deltas. Decode with this column's
                // minimum inside the cast, including equal literal and activity columns.
                if (minimum) code += " + " + std::to_string(minimum) + "ULL";
                code += ")";
                continue;
            }
            code += ")";
            const auto base = proto.integers[field.column].value;
            if (original.value > base) code += " + " + std::to_string(original.value - base) + "U";
            if (original.value < base) code += " - " + std::to_string(base - original.value) + "U";
        }
        if (fields.empty() || fields.size() > maxFields) continue;
        std::stable_sort(fields.begin(), fields.end(), [](auto a, auto b) { return a.bytes > b.bytes; });
        const auto id = std::to_string(group);
        const auto type = "SharedParams_" + id;
        const auto table = "kSharedParams_" + id + "[" + std::to_string(slots.size()) + "]";
        auto declaration = "struct " + type + " {\n";
        std::size_t bytes = 0;
        for (const auto& field : fields) {
            bytes += field.bytes;
            declaration += "    std::uint" + std::to_string(field.bytes * 8) + "_t f" +
                           std::to_string(field.column) + ";\n";
        }
        const auto align = fields.front().bytes;
        const auto stride = ((bytes + align - 1) / align) * align;
        declaration += "};\nstatic_assert(sizeof(" + type + ") == " +
            std::to_string(stride) + ");\nstatic const " + type + " " + table + ";";
        const auto prefix = model.className + "::Impl::";
        auto definition = "const " + prefix + type + " " + prefix + table + " = {\n";
        for (std::size_t row = 0; row < slots.size(); ++row) {
            const auto site = slots[row];
            calls[site] = {group, row, proto.usesAgain, proto.usesPending};
            definition += "    {";
            for (const auto& field : fields) {
                const auto& item = bodies[site].integers[field.column];
                definition += (field.bias ? std::to_string(item.value - field.bias) : item.spelling) + ",";
            }
            definition += "},\n";
        }
        helpers.push_back({std::move(code), definition + "};\n", std::move(declaration), {}});
        if (!proto.usesAgain) {
            // A subscript can reuse a column first seen as a literal.
            for (const auto& field : fields)
                helpers.back().bounds.push_back({field.column, field.minimum, field.maximum});
        }
        helpers.back().pending = proto.usesPending;
        helpers.back().again = proto.usesAgain;
        // Every row must have a private prefix, a state-only write tail
        // and the same ordered boundary cells. No row can update them.
        const auto guard = shape.privateWrites.find(nodes[slots.front()]);
        if (!proto.usesPending && !proto.usesAgain && guard != shape.privateWrites.end() &&
            !guard->second.controls.empty() && std::ranges::all_of(slots, [&](auto site) {
                const auto found = shape.privateWrites.find(nodes[site]);
                return found != shape.privateWrites.end() && found->second.controls == guard->second.controls;
            }))
            helpers.back().controls = &guard->second;
        for (std::size_t row = 0; row < slots.size();) {
            const auto site = slots[row];
            auto& run = calls[site].run;
            while (site + run < calls.size() && site % 8 + run < 8 &&
                   (!shape.activity.parallel || site + run < shape.activity.taskEnd[site]) &&
                   calls[site + run].group == group && calls[site + run].row == row + run)
                ++run;
            row += run;
        }
        ++group;
    }
    return calls;
}

// Guard only consecutive byte ORs of the same change bit. A zero mask
// otherwise still pays for table lookups and read-modify-write operations.
void guardSharedPublications(std::string& code)
{
    constexpr std::string_view marker = "], static_cast<std::uint8_t>(-";
    constexpr std::string_view compare = "const std::uint8_t change_bit = static_cast<std::uint8_t>(next ";
    constexpr std::string_view atomicPrefix = "Sync::orByte(active_[";
    constexpr std::string_view localPrefix = "grh_runtime::Sync<false>::orByte(active_[";
    const auto isOrByte = [&](std::string_view text) {
        return text.starts_with(atomicPrefix) || text.starts_with(localPrefix);
    };
    const std::string_view body = code;
    auto first = std::min(body.find(atomicPrefix), body.find(localPrefix));
    if (first == body.npos || (first && body[first - 1] != '\n')) return;
    auto start = first, end = first;
    std::string_view flag;
    unsigned count = 0;
    while (isOrByte(body.substr(end))) {
        const auto newline = body.find('\n', end);
        if (newline == body.npos) return;
        const auto line = body.substr(end, newline - end);
        const auto pos = line.find(marker);
        if (pos == line.npos || line.find(';') != line.size() - 1) return;
        const auto tail = line.substr(pos + marker.size());
        const auto split = tail.find(") & ");
        if (split == tail.npos || (count && tail.substr(0, split) != flag)) return;
        ByteLine mask{tail.substr(split + 4)};
        std::size_t value;
        const bool parameter = mask.take("static_cast<std::uint32_t>(p.f");
        if (!mask.number(value) || mask.rest != (parameter ? "));" : "U);")) return;
        flag = tail.substr(0, split);
        ++count;
        end = newline + 1;
    }
    if (count < 2 || body.find("p.f", first) >= end) return;
    if (flag == "change_bit") {
        const auto pos = body.rfind(compare, first);
        if (pos == body.npos) return;
        auto rest = body.substr(pos + compare.size(), first - pos - compare.size());
        if (!rest.starts_with("!= grh_state_") && !rest.starts_with("!= grh_storage_") &&
            !rest.starts_with("^ grh_storage_")) return;
        rest.remove_prefix(rest.starts_with("^ ") ? 2 : 3);
        const auto split = rest.find(");\n");
        if (split == rest.npos || rest.substr(0, split).find('\n') != rest.npos ||
            rest.substr(split + 3) != std::string(rest.substr(0, split)) + " = next;\n") return;
        start = first - rest.size() + split + 3;
    } else {
        // A grouped commit may already have updated several cells. Only
        // predicate its notifications, never move the individual stores.
        ByteLine local{flag};
        std::size_t index;
        if (!local.take("grh_v") || !local.number(index) || !local.rest.empty() ||
            body.find("std::uint8_t " + std::string(flag) + " = 0;") >= first) return;
    }
    const auto guard = "if (" + std::string(flag) + ") {\n";
    code.insert(end, "}\n");
    code.insert(start, guard);
}

// Recognize a private OR reduction of (byte tag == query) & valid. At this
// point the parameterizer has left only row-invariant indices as literals.
std::string packSharedTags(const Skeleton& model, std::string& code)
{
    constexpr std::string_view equality = "]) == static_cast<std::uint32_t>(grh_v";
    constexpr std::string_view cast = " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(";
    const std::string_view body = code;
    const auto eq = body.find(equality);
    if (eq == body.npos) return {};
    const auto begin = body.rfind('\n', eq) + 1;
    const auto local = [](std::size_t v) { return "grh_v" + std::to_string(v); };
    const auto decl = [&](std::size_t v) { return "std::uint8_t " + local(v) + "{};"; };
    ByteLine cursor{body.substr(begin)};
    const auto takeLine = [](ByteLine& line) {
        if (!line.take(")));\n")) return false;
        while (line.take("\n")) {}
        return true;
    };
    struct Lane {
        std::size_t tag, valid, match, term;
    };
    std::vector<Lane> lanes;
    std::size_t pool = 0, query = 0;
    while (lanes.size() < 8) {
        auto line = cursor;
        Lane lane;
        std::size_t field, key;
        if (!line.take("grh_v") || !line.number(lane.match) || !line.take(cast) ||
            !line.take("grh_storage_") || !line.number(field) || !line.take("[") || !line.number(lane.tag) ||
            !line.take(equality) || !line.number(key) || !takeLine(line)) break;
        if (!lanes.empty() && (field != pool || key != query)) return {};
        pool = field;
        query = key;
        if (!line.take("grh_v") || !line.number(lane.term) || !line.take(cast) ||
            !line.take("grh_storage_" + std::to_string(pool) + "[") || !line.number(lane.valid) ||
            !line.take("]) & static_cast<std::uint32_t>(" + local(lane.match)) || !takeLine(line)) return {};
        lanes.push_back(lane);
        cursor = line;
    }
    if (lanes.size() < 4 || body.find(decl(query)) >= begin) return {};

    // Check the whole helper for writes and escaped addresses before moving
    // any read out of the loop. The only accepted pool uses are scalar loads.
    const auto array = "grh_storage_" + std::to_string(pool);
    const auto capacity = skeleton_detail::bytePoolSize(model, array);
    for (const auto& lane : lanes)
        if (lane.tag >= capacity || lane.valid >= capacity) return {};
    for (auto pos = body.find(array); pos != body.npos; pos = body.find(array, pos + array.size())) {
        const auto suffix = body.substr(pos + array.size());
        if (!suffix.empty() && std::isdigit(static_cast<unsigned char>(suffix.front()))) continue;
        if (!suffix.starts_with('[')) return {};
        const auto prefix = body.substr(0, pos);
        if (prefix.ends_with("static_cast<std::uint32_t>(") && skeleton_detail::byteAccess(suffix, ")")) continue;
        if (prefix.ends_with("__builtin_unpredictable((") && skeleton_detail::byteAccess(suffix, " != 0)) ? ")) continue;
        ByteLine load{prefix.substr(prefix.rfind('\n') + 1)};
        std::size_t index;
        if (!load.take("const auto grh_v") || !load.number(index) || load.rest != " = " ||
            !skeleton_detail::byteAccess(suffix, ";")) return {};
    }

    std::vector<std::size_t> removed;
    for (const auto& lane : lanes) {
        removed.push_back(lane.match);
        removed.push_back(lane.term);
    }
    auto result = lanes.front().term;
    for (std::size_t i = 1; i < lanes.size(); ++i) {
        std::size_t dest;
        if (!cursor.take("grh_v") || !cursor.number(dest) || !cursor.take(cast) ||
            !cursor.take(local(result) + ") | static_cast<std::uint32_t>(" + local(lanes[i].term)) ||
            !takeLine(cursor)) return {};
        result = dest;
        if (i + 1 < lanes.size()) removed.push_back(result);
    }
    std::unordered_map<std::size_t, unsigned> references;
    for (auto pos = body.find("grh_v"); pos != body.npos; pos = body.find("grh_v", pos + 5)) {
        std::size_t index;
        if (ByteLine{body.substr(pos + 5)}.number(index)) ++references[index];
    }
    // Exactly one declaration, definition and use for every eliminated value.
    for (auto v : removed)
        if (references[v] != 3 || body.find(decl(v)) >= begin) return {};
    if (body.find(decl(result)) >= begin) return {};

    std::string tags, valid;
    for (const auto& lane : lanes) {
        tags += array + "[" + std::to_string(lane.tag) + "], ";
        valid += array + "[" + std::to_string(lane.valid) + "], ";
    }
    const auto end = body.size() - cursor.rest.size();
    code.replace(begin, end - begin, local(result) +
        " = (std::bit_cast<std::uint64_t>((grh_tags == " + local(query) +
        ") & grh_valid) & 0x0101010101010101ULL) != 0;\n");
    for (auto v : removed) {
        const auto declaration = decl(v);
        code.erase(code.find(declaration), declaration.size());
    }
    // Comparison produces all ones or zero. Only the low bit of each
    // validity byte may participate. Unused lanes have zero validity.
    return "using GrhTagBytes = std::uint8_t __attribute__((vector_size(8)));\n"
           "const GrhTagBytes grh_tags = {" + tags + "};\n"
           "const GrhTagBytes grh_valid = {" + valid + "};";
}

// Bind invariant boundary loads at loop entry. The usual path supplies
// constants only after checking their exact values. Both paths execute
// the same row predicates, priority selects, commits and publications.
void bindWriteControls(Code& loop, const Shape::PrivateWrites& guard)
{
    const auto& cells = guard.controls;
    std::string params, values, constants, test;
    for (std::size_t i = 0; i < cells.size(); ++i) {
        const auto& [cell, high] = cells[i];
        if (std::ranges::none_of(loop, [&](const auto& s) { return s.code.find(cell) != s.code.npos; }))
            return;
        if (i) {
            params += ", ";
            values += ", ";
            constants += ", ";
            test += " & ";
        }
        const auto value = high ? "1U" : "0U";
        params += "std::uint8_t grh_ctrl_" + std::to_string(i);
        values += cell;
        constants += value;
        test += "(" + cell + " == " + value + ")";
    }
    for (std::size_t i = 0; i < cells.size(); ++i) {
        const auto& cell = cells[i].cell;
        const auto name = "grh_ctrl_" + std::to_string(i);
        for (auto& statement : loop) {
            auto& text = statement.code;
            for (auto pos = text.find(cell); pos != text.npos; pos = text.find(cell, pos + name.size()))
                text.replace(pos, cell.size(), name);
        }
    }
    loop.insert(loop.begin(), ModelStatement{"const auto grh_run = [&](" + params + ") __attribute__((always_inline)) {"});
    loop.emplace_back("};\nif (" + test + ") [[likely]] grh_run(" + constants + ");\nelse grh_run(" + values + ");");
}

void emitSharedHelpers(Skeleton& model, std::vector<SharedGroup>& helpers)
{
    auto& functions = model.functions;
    std::size_t memoBudget = 1U << 20;
    for (std::size_t group = 0; group < helpers.size(); ++group) {
        auto& helper = helpers[group];
        if (!(helper.single || helper.masked || helper.sparse || helper.bytes)) continue;
        model.privateMembers.push_back(std::move(helper.declaration));
        const auto id = std::to_string(group);
        const auto type = "SharedParams_" + id;
        std::string extra;
        if (helper.pending) extra += ", std::uint8_t& pendingByte, std::uint8_t eligibleByte";
        if (helper.again) extra += ", bool& again";
        const auto rows = "const " + type + "* __restrict__ grh_rows" + extra;
        const auto& code = helper.code;
        if (helper.single)
            addFunction(functions, "[[gnu::noinline]] void", "compute_shared_" + id,
                        "const " + type + "& __restrict__ p" + extra, {code});
        if (helper.masked) {
            Code loop;
            auto row = code;
            // Memoized rows share a mutable cache across invocations of this helper.
            if (model.simThreads == 1 && !helper.again && !helper.controls) {
                if (!skeleton_detail::cacheByteRow(model, row, helper.bounds, group, memoBudget))
                    skeleton_detail::packByteStores(model, row, helper.bounds);
            }
            if (helper.pending) {
                // A publication may wake a later eligible bit in this run.
                loop = {"unsigned grh_done = 0;",
                        "while (const unsigned grh_m = (pendingByte & grh_run_mask) & ~grh_done) {",
                        "    const auto grh_b = static_cast<unsigned>(__builtin_ctz(grh_m));",
                        "    grh_done |= 1U << grh_b;",
                        "    const auto& p = grh_rows[grh_b - grh_bit0];", std::move(row), "}"};
            } else {
                if (!helper.again) {
                    guardSharedPublications(row);
                    if (helper.wideMask) {
                        auto preamble = packSharedTags(model, row);
                        if (!preamble.empty()) loop.emplace_back(std::move(preamble));
                    }
                }
                loop.emplace_back("do {");
                loop.emplace_back(helper.wideMask
                    ? "    const auto& p = grh_rows[static_cast<unsigned>(__builtin_ctzll(grh_m))];"
                    : "    const auto& p = grh_rows[static_cast<unsigned>(__builtin_ctz(grh_m))];");
                loop.emplace_back(std::move(row));
                loop.emplace_back(helper.wideMask ? "    grh_m &= grh_m - 1ULL;" : "    grh_m &= grh_m - 1U;");
                loop.emplace_back("} while (grh_m);");
                if (helper.wideMask && helper.controls) bindWriteControls(loop, *helper.controls);
            }
            const auto mask = helper.pending ? "unsigned grh_bit0, unsigned grh_run_mask, " :
                              helper.wideMask ? "std::uint64_t grh_m, " : "unsigned grh_m, ";
            addFunction(functions, "[[gnu::noinline]] void", "compute_shared_mask_" + id,
                        mask + rows, std::move(loop));
        }
        if (helper.sparse)
            addFunction(functions, "[[gnu::noinline]] void", "compute_shared_sparse_" + id,
                        "unsigned grh_m, std::uint32_t grh_map, " + rows, {
                "do {",
                "    const auto grh_b = static_cast<unsigned>(__builtin_ctz(grh_m));",
                "    const auto& p = grh_rows[(grh_map >> (grh_b * 3U)) & 7U];",
                code, "    grh_m &= grh_m - 1U;", "} while (grh_m);"});
        if (helper.bytes)
            addFunction(functions, "[[gnu::noinline]] void", "compute_shared_bytes_" + id,
                        "std::size_t grh_b0, unsigned grh_n, " + rows, {
                "for (unsigned grh_i = 0; grh_i < grh_n; ++grh_i, grh_rows += 8) {",
                "    const auto grh_byte = grh_b0 + grh_i;",
                "    if (grh_n - grh_i >= 8 && !(grh_byte & 7U) && !hasActivity(grh_byte >> 3)) {",
                "        grh_i += 7;",
                "        grh_rows += 56;",
                "        continue;",
                "    }",
                "    if (unsigned grh_m = Sync::loadByte(active_[grh_byte])) {",
                "        Sync::clearByte(active_[grh_byte], 255);",
                "        do {",
                "            const auto& p = grh_rows[static_cast<unsigned>(__builtin_ctz(grh_m))];",
                code, "            grh_m &= grh_m - 1U;", "        } while (grh_m);", "    }", "}"});
        functions.back().tableDefinition = std::move(helper.table);
    }
}

// shape_detail::gate emits a flat disjunction of stable pulse tests.
using Pulses = std::vector<std::string_view>;
constexpr std::size_t sparseFanout = 64;
std::optional<Pulses> batchPulseUnion(const Shape& shape, std::span<const partition::NodeId> nodes,
                                      bool uniform)
{
    Pulses clauses;
    for (const auto node : nodes) {
        std::string_view gate = shape.nodeGates[node];
        for (;;) {
            const auto end = gate.find(" || ");
            const auto clause = gate.substr(0, end);
            if (clause.empty() || clause == "true") return {};
            if (std::ranges::find(clauses, clause) == clauses.end()) {
                if (!uniform && clauses.size() == 8) return {};
                clauses.push_back(clause);
            }
            if (end == gate.npos) break;
            gate.remove_prefix(end + 4);
        }
        if (uniform) break;
    }
    return clauses;
}

struct EventBatch {
    std::size_t firstWord, endWord;
    bool aligned, singleWord;
    std::optional<Pulses> pulses;
    std::string invocation;
    Origin origin;
    std::string topInvocation{};
    std::size_t task = 0;
    bool sparse = false;
};
using ThreadSequence = std::vector<EventBatch>;

struct ByteDispatcher {
    Code body{"bool again = false;"};
    bool scalarPulses = false;

    // Keep long gates scalar even when cached pulses spill to the stack.
    std::string pulseTest(std::string_view gate) {
        if (std::ranges::count(gate, '|') < 6) return std::string(gate);
        if (!scalarPulses) {
            body.front().code += R"CPP(
const auto grh_clause = [](bool pulse) {
#if defined(__clang__) && defined(__x86_64__)
    __asm__("" : "+r"(pulse));
#endif
    return pulse;
};)CPP";
            scalarPulses = true;
        }
        std::string result;
        for (;;) {
            const auto end = gate.find(" || ");
            if (!result.empty()) result += " || ";
            result += "grh_clause(" + std::string(gate.substr(0, end)) + ")";
            if (end == gate.npos) return result;
            gate.remove_prefix(end + 4);
        }
    }

    std::optional<std::string> openGate;
    // Only skip an entirely idle interval. The individual guards still
    // observe words dirtied by earlier batches within the same group.
    struct ActivityGroup {
        std::size_t firstCall, prefix, firstWord, endWord;
    };
    std::optional<ActivityGroup> group;
    void finishGroup() {
        if (group && body.size() - group->firstCall >= 4) {
            const auto words = group->endWord - group->firstWord;
            body[group->firstCall].code.insert(group->prefix, "if (__builtin_expect(hasActivity<" +
                std::to_string(words) + ">(" + std::to_string(group->firstWord) + "), 0)) {\n");
            body.back().code += "\n}";
        }
        group.reset();
    }

    bool extendsGroup(std::size_t firstWord, std::size_t endWord, bool aligned,
                      const std::optional<std::string>& gate) const {
        return group && aligned && gate == openGate &&
               (firstWord == group->endWord || firstWord + 1 == group->endWord) &&
               endWord - group->firstWord <= 16 && firstWord - group->firstWord < 8 &&
               (firstWord % 8 != 0 || body.size() - group->firstCall < 4);
    }

    void append(std::size_t firstWord, std::size_t endWord, bool aligned, bool singleWord,
                const std::optional<std::string>& gate, const std::string& invocation,
                const Origin& origin) {
        std::string call;
        if (group && !extendsGroup(firstWord, endWord, aligned, gate)) finishGroup();
        if (gate != openGate) {
            if (openGate) body.back().code += "\n}";
            if (gate) call += "if (" + pulseTest(*gate) + ") {\n";
            openGate = gate;
        }
        if (aligned && endWord - firstWord <= 16) {
            if (!group) group = ActivityGroup{body.size(), call.size(), firstWord, endWord};
            group->endWord = endWord;
        }
        if (singleWord)
            call += "if (__builtin_expect(hasActivity(" + std::to_string(firstWord) + "), 0)) ";
        else if (aligned)
            call += "if (__builtin_expect(hasActivity<" + std::to_string(endWord - firstWord) + ">(" +
                    std::to_string(firstWord) + "), 0)) ";
        body.emplace_back(call + invocation, origin);
    }


    Code finish() {
        if (body.size() == 1) return {"return false;"};
        finishGroup();
        if (openGate) body.back().code += "\n}";
        body.push_back("return again;");
        return std::move(body);
    }
};

std::string_view dominantPulse(const std::map<std::string_view, std::size_t>& frequency)
{
    std::string_view dominant;
    std::size_t maximum = 31;
    for (const auto& [pulse, count] : frequency) {
        if (count <= maximum) continue;
        maximum = count;
        dominant = pulse;
    }
    return dominant;
}

// Each auxiliary byte has one consumer and a set of mutually ordered
// publishers. The consumer drains its spans before testing any batch.
struct PublicationPlanes {
    struct Span {
        std::size_t begin = partition::noNode, end = 0, width = 0;
    };
    std::vector<Span> spans;
    static constexpr std::size_t limit = 2;
    std::vector<std::array<std::size_t, limit>> offsets;

    std::string address(std::size_t byte, std::size_t plane) const {
        return "grh_incoming_[" + std::to_string(offsets[byte][plane]) + "]";
    }

    std::string load(std::size_t byte) const {
        auto result = "Sync::loadByte(active_[" + std::to_string(byte) + "])";
        if (offsets.empty() || offsets[byte][0] == partition::noNode) return result;
        for (std::size_t i = 0; i < limit && offsets[byte][i] != partition::noNode; ++i)
            result += " | " + address(byte, i);
        return "(" + result + ")";
    }

    void prependDrain(Code& body, std::size_t task) const {
        if (spans.empty()) return;
        const auto [begin, end, width] = spans[task];
        if (!width) return;
        // Every byte of the span is private to the same consumer, even
        // where a particular plane has no publishers. Merge in one pass.
        const auto first = std::to_string(begin);
        const auto size = std::to_string(end - begin);
        std::string code = "{\n    auto* dst = &active_[" + first + "];\n";
        std::string mask, clear;
        for (std::size_t i = 0; i < width; ++i) {
            const auto src = "src" + std::to_string(i);
            code += "    auto* " + src + " = &" + address(begin, i) + ";\n";
            if (i) mask += " | ";
            mask += src + "[i]";
            clear += "    std::memset(" + src + ", 0, " + size + ");\n";
        }
        code += "    for (std::size_t i = 0; i < " + size + "; ++i) dst[i] |= " + mask + ";\n";
        body.insert(body.begin(), code + clear + "}");
    }
};

PublicationPlanes separatePublishers(Skeleton& model, const partition::Schedule& schedule,
                                     const ActivityPlan& activity, const partition::MTaskOrder& order,
                                     std::vector<Code>& nodes,
                                     std::vector<std::vector<ModelFunction>>& helpers)
{
    const auto& tasks = schedule.mtasks->tasks;
    std::vector<std::size_t> owner(schedule.compute.size());
    for (const auto& task : tasks)
        std::fill_n(owner.begin() + task.slotBegin, task.slotCount, task.id);

    // Plan direct calls before sharing. The choice of a destination
    // array becomes part of the structural key of each helper.
    std::vector<std::pair<std::size_t, Code*>> bodies;
    for (std::size_t slot = 0; slot < nodes.size(); ++slot)
        bodies.emplace_back(owner[slot], &nodes[slot]);
    for (auto& group : helpers) {
        for (auto& fn : group) {
            ByteLine cursor{fn.name};
            std::size_t node;
            if (cursor.take("compute_node_") && cursor.number(node))
                bodies.emplace_back(owner.at(activity.slots.at(node)), &fn.statements);
        }
    }

    constexpr std::string_view prefix = "Sync::orByte(active_[";
    const auto visit = [&](auto handle) {
        for (auto [task, code] : bodies) {
            for (auto& statement : *code) {
                auto& text = statement.code;
                for (std::size_t pos = 0; (pos = text.find(prefix, pos)) != text.npos;) {
                    const auto start = pos;
                    pos += prefix.size();
                    // Only rewrite complete generated call statements. In
                    // particular, a quoted diagnostic can contain this text.
                    const auto before = std::string_view(text).substr(0, start);
                    const auto last = before.find_last_not_of(" \t");
                    if (last != before.npos && before[last] != '\n') continue;
                    ByteLine cursor{std::string_view(text).substr(pos)};
                    std::size_t byte;
                    if (!cursor.number(byte) || !cursor.take("],") || byte >= owner.size() / 8) continue;
                    const auto dst = owner[byte * 8];
                    if (dst == task || dst != owner[byte * 8 + 7]) continue;
                    pos = start + handle(byte, task, text, start);
                }
            }
        }
    };
    std::vector<std::map<std::size_t, std::size_t>> counts(owner.size() / 8);
    visit([&](auto byte, auto task, auto&, auto) {
        ++counts[byte][task];
        return prefix.size();
    });
    PublicationPlanes result;
    result.spans.resize(tasks.size());

    struct Chain {
        std::vector<std::size_t> tasks;
        std::size_t weight = 0;
    };
    for (std::size_t b = 0; b < counts.size(); ++b) {
        if (counts[b].empty()) continue;
        std::vector<std::pair<std::size_t, std::size_t>> row(counts[b].begin(), counts[b].end());
        std::ranges::stable_sort(row, std::greater{}, [](const auto& item) { return item.second; });
        std::vector<Chain> chains;
        for (auto [task, sites] : row) {
            // A projected mode can omit an intermediate task. Checking
            // adjacent pairs alone would then leave a hole in the proof.
            auto it = std::ranges::find_if(chains, [&](const auto& chain) {
                return std::ranges::all_of(chain.tasks, [&](auto other) { return order.ordered(other, task); });
            });
            if (it == chains.end()) it = chains.emplace(it);
            it->tasks.push_back(task);
            it->weight += sites;
        }
        std::ranges::stable_sort(chains, std::greater{}, &Chain::weight);
        // Reuse the site counters as a task-to-plane map for the second pass.
        counts[b].clear();
        const auto width = std::min(PublicationPlanes::limit, chains.size());
        for (std::size_t i = 0; i < width; ++i)
            for (auto task : chains[i].tasks) counts[b].emplace(task, i);
        auto& span = result.spans[owner[b * 8]];
        span.begin = std::min(span.begin, b);
        span.end = b + 1;
        span.width = std::max(span.width, width);
    }

    // Pack the planes of each consumer side by side, keeping successive
    // consumers on separate cache lines. All indices are folded at emission.
    result.offsets.resize((owner.size() + 7) / 8);
    for (auto& row : result.offsets) row.fill(partition::noNode);
    std::size_t size = 0;
    for (const auto& span : result.spans) {
        if (!span.width) continue;
        size = (size + 63) / 64 * 64;
        for (std::size_t i = 0; i < span.width; ++i)
            for (auto b = span.begin; b < span.end; ++b)
                result.offsets[b][i] = size++;
    }
    if (!size) return {};
    visit([&](auto byte, auto task, auto& text, auto pos) {
        const auto it = counts[byte].find(task);
        if (it == counts[byte].end()) return prefix.size();
        const auto replacement = "grh_runtime::Sync<false>::orByte(" + result.address(byte, it->second);
        text.replace(pos, prefix.size() + std::to_string(byte).size() + 1, replacement);
        return replacement.size();
    });
    const auto init = std::ranges::find(model.functions, "init", &ModelFunction::name);
    if (init == model.functions.end()) throw std::logic_error("Missing activity initialization");
    model.privateMembers.insert(model.privateMembers.begin() + 1,
        "alignas(64) std::array<std::uint8_t, " + std::to_string(size) + "> grh_incoming_{};");
    init->statements.insert(init->statements.begin(), "grh_incoming_.fill(0);");
    if (model.snapshot) model.snapshotFields.push_back("grh_incoming_");
    return result;
}

// Only detector pulses are invariant across the opaque calls. Keep every
// activity load in the original order, including within a grouped span.
void emitEventDispatch(const core::Graph& graph, Skeleton& model, std::vector<ThreadSequence>& sequences,
                       const partition::Schedule& schedule, const std::map<std::string_view, std::size_t>& uses,
                       const Shape& shape, bool trackTopActive, const PublicationPlanes& planes)
{
    std::map<std::string_view, std::size_t> frequency;
    for (const auto& sequence : sequences) {
        for (const auto& batch : sequence) {
            if (batch.pulses)
                for (auto pulse : *batch.pulses) ++frequency[pulse];
        }
    }
    const auto dominant = dominantPulse(frequency);
    std::map<std::string_view, std::vector<std::pair<std::size_t, unsigned>>> sparseGateMasks;
    if (trackTopActive && !dominant.empty()) {
        for (std::size_t slot = 0; slot < schedule.compute.size(); ++slot) {
            auto gates = batchPulseUnion(shape, std::span(&schedule.compute[slot], 1), true);
            if (!gates) continue;
            const auto b = slot / 8;
            const unsigned bit = 1U << (slot % 8);
            for (const auto g : *gates) {
                if (g == dominant || !uses.contains(g) || uses.at(g) > sparseFanout) continue;
                auto& list = sparseGateMasks[g];
                if (!list.empty() && list.back().first == b) list.back().second |= bit;
                else list.emplace_back(b, bit);
            }
        }
    }
    enum class Mode { Top, Fast, Slow, Sparse };
    const auto emitSequence = [&](const std::string& name, Mode mode, ThreadSequence calls) {
        const bool projected = mode == Mode::Top || mode == Mode::Sparse;
        for (auto& batch : calls) {
            if (projected) {
                batch.pulses.reset();
                if (mode == Mode::Top) batch.invocation = batch.topInvocation;
                else if (!batch.sparse) batch.invocation.clear();
            } else if (batch.pulses && std::erase(*batch.pulses, dominant) && mode == Mode::Fast) {
                batch.pulses.reset();
            }
        }
        const bool split = !projected && calls.size() > 256;
        Code parent{"bool again = false;"};
        std::size_t chunk = 0;
        std::size_t i = 0;
        do {
            ByteDispatcher dispatch;
            std::map<std::string_view, std::string> cache;
            Code body;
            const auto begin = i;
            for (; i < calls.size(); ++i) {
                const auto& batch = calls[i];
                std::optional<std::string> gate;
                if (batch.pulses) {
                    gate.emplace();
                    for (const auto pulse : *batch.pulses) {
                        const auto [it, added] = cache.try_emplace(pulse, "grh_p" + std::to_string(cache.size()));
                        if (added) {
                            std::string test(pulse);
                            // Separate the loads themselves, before SLP can gather disjoint pulse bytes.
                            if (frequency.size() >= 4) {
                                if (body.empty()) body.emplace_back(R"CPP(const auto grh_pulse = [](bool pulse) {
#if defined(__clang__) && defined(__x86_64__)
    __asm__ volatile("" : "+r"(pulse) : : "memory");
#endif
    return pulse;
};)CPP");
                                test = "grh_pulse(" + test + ")";
                            }
                            body.emplace_back("const bool " + it->second + " = " + test + ";", batch.origin);
                        }
                        if (!gate->empty()) *gate += " || ";
                        *gate += it->second;
                    }
                }
                if ((!gate || !gate->empty()) && !batch.invocation.empty())
                    dispatch.append(batch.firstWord, batch.endWord, batch.aligned, batch.singleWord, gate,
                                    batch.invocation, batch.origin);
                // Leave room for the rest of an at most eight-call word group.
                if (split && i + 1 - begin >= 240 && i + 1 < calls.size()) {
                    const auto& next = calls[i + 1];
                    if (batch.pulses != next.pulses ||
                        !dispatch.extendsGroup(next.firstWord, next.endWord, next.aligned, gate)) {
                        ++i;
                        break;
                    }
                }
            }
            auto code = dispatch.finish();
            body.insert(body.end(), std::make_move_iterator(code.begin()), std::make_move_iterator(code.end()));
            if (!split) {
                addFunction(model.functions, "bool", name, "", std::move(body));
                return;
            }
            const auto child = name + "_" + std::to_string(chunk++);
            addFunction(model.functions, "[[gnu::noinline]] bool", child, "", std::move(body));
            parent.emplace_back("again |= " + child + "();");
        } while (i < calls.size());
        parent.emplace_back("return again;");
        addFunction(model.functions, "bool", name, "", std::move(parent));
    };
    const auto emit = [&](const std::string& name, Mode mode) {
        if (sequences.size() == 1) return emitSequence(name, mode, sequences.front());

        const auto& tasks = schedule.mtasks->tasks;
        std::vector<ThreadSequence> batches(tasks.size());
        std::vector<bool> keep(tasks.size());
        for (const auto& seq : sequences) {
            for (const auto& batch : seq) {
                batches[batch.task].push_back(batch);
                if (mode == Mode::Top ? !batch.topInvocation.empty() : mode != Mode::Sparse || batch.sparse)
                    keep[batch.task] = true;
            }
        }
        const auto pred = partition::projectMTaskPredecessors(graph, schedule, keep);
        const auto count = std::ranges::count(keep, true);
        if (!count) {
            addFunction(model.functions, "bool", name, "", {"return false;"});
            return;
        }

        // Each mode numbers its retained tasks densely in the original slot order.
        std::vector<std::size_t> index(tasks.size());
        std::size_t next = 0, edges = 0;
        Code body{"static constexpr std::array<grh_runtime::ComputePlan::Task, " + std::to_string(count) +
                  "> tasks{{"};
        Code rows;
        for (const auto& task : tasks) {
            const auto id = task.id;
            if (!keep[id]) continue;
            index[id] = next++;
            const auto child = name + "_task_" + std::to_string(id);
            emitSequence(child, mode, std::move(batches[id]));
            planes.prependDrain(model.functions.back().statements, id);
            std::string row;
            for (auto p : pred[id]) row += std::to_string(index[p]) + ", ";
            if (!row.empty()) {
                row.pop_back();
                rows.emplace_back(std::move(row));
            }
            edges += pred[id].size();
            body.emplace_back("    {[](void* p) { return static_cast<Impl*>(p)->" + child + "(); }, " +
                              std::to_string(task.thread) + ", " + std::to_string(edges) + "},");
        }
        body.emplace_back("}};");
        body.emplace_back("static constexpr std::array<std::uint32_t, " + std::to_string(edges) + "> pred{");
        for (auto& row : rows) body.push_back(std::move(row));
        body.emplace_back("};");
        if ((mode == Mode::Top || mode == Mode::Sparse) && count <= 128) {
            body.emplace_back("(void)tasks;");
            body.emplace_back("(void)pred;");
            body.emplace_back("bool again = false;");
            for (const auto& task : tasks) {
                if (keep[task.id]) body.emplace_back("again |= " + name + "_task_" + std::to_string(task.id) + "();");
            }
            body.emplace_back("return again;");
        } else {
            const auto plan = name + "_plan_";
            model.privateMembers.emplace_back("grh_runtime::ComputePlan " + plan + ";");
            body.emplace_back("return " + plan + ".run(mt_pool_, this, runtime_.evaluationCount(), tasks, pred);");
        }
        addFunction(model.functions, "bool", name, "", std::move(body));
    };
    const auto emitMode = [&](const std::string& name, Mode mode) {
        emit(name, mode);
        if (!trackTopActive) return;
        auto& fn = model.functions.back();
        if (mode == Mode::Top) {
            if (fn.statements.size() != 1 || fn.statements.front().code != "return false;")
                fn.statements.insert(fn.statements.begin(), "if (!may_have_top_active_) return false;");
            return;
        }
        if (mode == Mode::Sparse) {
            if (sparseGateMasks.empty()) {
                fn.statements.insert(fn.statements.begin(), {
                    "if (!may_have_top_active_) return false;",
                    "may_have_top_active_ = true;"
                });
            } else if (sparseGateMasks.size() <= 32) {
                Code guard{"if (!may_have_top_active_) {", "    bool grh_sparse_ready = false;"};
                for (const auto& [gate, bytes] : sparseGateMasks) {
                    std::string check;
                    for (const auto& [b, m] : bytes) {
                        if (!check.empty()) check += " | ";
                        check += "(" + planes.load(b) + " & " + std::to_string(m) + "U)";
                    }
                    guard.emplace_back("    if (!grh_sparse_ready && (" + std::string(gate) + ") && ((" +
                                       check + ") != 0)) grh_sparse_ready = true;");
                }
                guard.emplace_back("    if (!grh_sparse_ready) return false;");
                guard.emplace_back("}");
                guard.emplace_back("may_have_top_active_ = true;");
                fn.statements.insert(fn.statements.begin(), guard.begin(), guard.end());
            } else {
                fn.statements.insert(fn.statements.begin(), "may_have_top_active_ = true;");
            }
        } else {
            fn.statements.insert(fn.statements.begin(), "may_have_top_active_ = true;");
        }
    };
    emitMode(sequences.size() == 1 ? "p_compute_top" : "p_compute_top_run", Mode::Top);
    std::string run = "p_compute_event_run()";
    if (dominant.empty()) {
        if (sequences.size() == 1) return emitMode("p_compute_event", Mode::Slow);
        emitMode("p_compute_event_run", Mode::Slow);
    } else {
        run = std::string(dominant) + " ? p_compute_event_fast() : ";
        emitMode("p_compute_event_fast", Mode::Fast);
        std::string frequent;
        for (auto [gate, count] : uses) {
            if (gate == dominant || count <= sparseFanout) continue;
            if (!frequent.empty()) frequent += " || ";
            frequent += gate;
        }
        const bool hasSparse = std::ranges::any_of(uses, [&](const auto& entry) {
            return entry.first != dominant && entry.second <= sparseFanout;
        });
        // Bound the extra predicate even on designs with many clocks.
        if (frequent.size() > 4096 || (frequent.empty() && !hasSparse && !trackTopActive)) {
            emitMode("p_compute_event_slow", Mode::Slow);
            run += "p_compute_event_slow()";
        } else if (frequent.empty()) {
            run += "p_compute_event_sparse()";
            emitMode("p_compute_event_sparse", Mode::Sparse);
        } else {
            emitMode("p_compute_event_slow", Mode::Slow);
            run += "(" + frequent + ") ? p_compute_event_slow() : p_compute_event_sparse()";
            emitMode("p_compute_event_sparse", Mode::Sparse);
        }
    }
    const auto wrapper = [&](const std::string& name, const std::string& invoke) {
        Code body{"return " + invoke + ";"};
        if (sequences.size() > 1) body = {
            "runtime_.setParallelCompute();", "bool again;", "try {", "    again = " + invoke + ";",
            "} catch (...) {", "    runtime_.cancelParallelCompute();", "    throw;", "}",
            "runtime_.endParallelCompute();", "return again;"};
        addFunction(model.functions, "bool", name, "", std::move(body));
    };
    if (sequences.size() > 1) wrapper("p_compute_top", "p_compute_top_run()");
    wrapper("p_compute_event", run);
}

struct PoolAccess {
    std::string_view pool;
    std::optional<std::uint64_t> cell;
};

// Only the first subscript selects the cell. A dynamic subscript aliases the entire pool.
std::vector<PoolAccess> poolAccesses(const SharedBody& body)
{
    std::vector<PoolAccess> accesses;
    const std::string_view key = body.key;
    std::size_t column = 0;
    for (std::size_t i = 0; i < key.size(); ++i) {
        if (key[i] == SharedBody::index || key[i] == SharedBody::literal) {
            ++column;
            continue;
        }
        if (key[i] != 'g' || (i && (key[i - 1] == '_' || std::isalnum(static_cast<unsigned char>(key[i - 1])))))
            continue;
        for (std::string_view prefix : {"grh_storage_", "grh_state_"}) {
            if (!key.substr(i).starts_with(prefix)) continue;
            const auto start = i + prefix.size();
            auto end = start;
            while (end < key.size() && key[end] >= '0' && key[end] <= '9') ++end;
            if (end == start) continue;
            std::optional<std::uint64_t> cell;
            if ((!i || key[i - 1] != '&') && end + 2 < key.size() && key[end] == '[' &&
                key[end + 1] == SharedBody::index && key[end + 2] == ']')
                cell = body.integers[column].value;
            accesses.push_back({key.substr(i, end - i), cell});
        }
    }
    return accesses;
}

// No pending-byte producer may be crossed. Read-only slots can share state cells.
void planSparseByte(const core::Graph& graph, const partition::Schedule& schedule, std::size_t begin,
                    std::span<SharedCall> calls, std::span<const SharedBody> bodies)
{
    std::array<std::optional<std::vector<PoolAccess>>, 8> accesses;
    const auto cells = [&](std::size_t i) -> const auto& {
        if (!accesses[i]) accesses[i] = poolAccesses(bodies[i]);
        return *accesses[i];
    };
    const auto independent = [&](std::size_t a, std::size_t b) {
        const auto safe = [&](std::size_t i, bool& writes) {
            if (bodies[i].key.empty() || bodies[i].usesPending) return false;
            for (const auto op : schedule.nodes[schedule.compute[begin + i]].members) {
                const auto kind = graph.opKind(op);
                if (partition::isWrite(kind)) writes = true;
                else if (!partition::isRead(kind) && operationEffect(graph, op) != core::OpEffect::Pure) return false;
                if (kind == simplify::fixedPoint || kind == dialect::grhsim::op::systemFunction) return false;
            }
            return true;
        };
        bool writes = false;
        if (!safe(a, writes) || !safe(b, writes)) return false;
        for (const auto& left : cells(a)) {
            if (!writes && left.pool.starts_with("grh_state_")) continue;
            for (const auto& right : cells(b))
                if (left.pool == right.pool && (!left.cell || !right.cell || left.cell == right.cell))
                    return false;
        }
        return true;
    };
    for (std::size_t bit = 0; bit < calls.size(); ++bit) {
        auto& first = calls[bit];
        if (!first.run || first.group == partition::noNode || first.usesPending) continue;
        unsigned mask = 0, map = 0, row = 0;
        for (auto i = bit; i < calls.size(); ++i) {
            if (calls[i].group != first.group) continue;
            if (calls[i].row != first.row + row) throw std::logic_error("Nonconsecutive shared byte rows");
            mask |= 1U << i;
            map |= row++ << (i * 3);
        }
        if (row == first.run) continue;
        bool safe = true;
        for (auto i = bit + 1; safe && (mask >> i); ++i) {
            if (mask & (1U << i)) continue;
            for (auto j = i + 1; safe && (mask >> j); ++j)
                if (mask & (1U << j)) safe = independent(j, i);
        }
        if (!safe) continue;
        first.sparseMask = mask;
        first.rowMap = map;
        first.run = 1;
        for (auto i = bit + 1; i < calls.size(); ++i)
            if (mask & (1U << i)) calls[i].run = 0;
    }
}

std::vector<std::size_t> firstForwardByte(const partition::Schedule& schedule, const Shape& shape)
{
    const auto& activity = shape.activity;
    const auto bytes = (schedule.compute.size() + 7) / 8;
    std::vector<std::size_t> forward(bytes, bytes);
    const auto publish = [&](partition::NodeId node, std::size_t word, std::uint64_t mask) {
        if (node == partition::noNode || activity.slots[node] == partition::noNode) return;
        const auto source = activity.slots[node] / 8;
        const auto begin = word * 8;
        if (begin + 8 <= source + 1 || begin >= forward[source]) return;
        if (begin <= source) mask &= UINT64_MAX << (8 * (source + 1 - begin));
        if (mask) forward[source] = std::min(forward[source], begin + std::countr_zero(mask) / 8);
    };
    for (std::size_t index = 0; index < schedule.boundaries.size(); ++index)
        for (const auto& target : activity.valueMasks(index))
            publish(schedule.boundaries[index].producer, target.word, target.mask);
    for (const auto& decoder : shape.decodeFamilies)
        for (const auto& target : decoder.words)
            publish(decoder.node, target.word, target.mask);
    for (std::size_t index = 0; index < schedule.states.size(); ++index)
        for (const auto writer : schedule.states[index].writers)
            for (const auto& target : activity.stateMasks(index))
                publish(writer, target.word, target.readers | target.writers);
    return forward;
}

bool canTakeBytes(std::span<const std::size_t> forward, std::size_t begin, std::size_t end)
{
    for (auto first = begin; first < end; first += 8) {
        const auto stop = std::min(first + 8, end);
        for (auto byte = first; byte < stop; ++byte)
            if (forward[byte] < stop) return false;
    }
    return true;
}

std::string writeRangeMask(const Shape& shape, std::span<const partition::NodeId> nodes)
{
    if (nodes.empty() || nodes.size() > 64) return {};
    std::string mask, longRuns, other;
    std::size_t terms = 0;
    std::uint64_t passthrough = 0;
    for (std::size_t begin = 0; begin < nodes.size();) {
        const auto first = shape.privateWrites.find(nodes[begin]);
        if (first == shape.privateWrites.end()) return {};
        const auto& guard = first->second;
        if (guard.index.empty() || guard.first >= guard.end) return {};
        if (!begin) other = guard.other;
        if (guard.other != other) return {};
        const auto stride = guard.end - guard.first;
        auto limit = guard.end;
        auto end = begin + 1;
        while (end < nodes.size()) {
            const auto next = shape.privateWrites.find(nodes[end]);
            if (next == shape.privateWrites.end()) return {};
            const auto& row = next->second;
            if (row.index != guard.index || row.first != limit || row.end <= row.first ||
                row.end - row.first != stride || row.other != other) break;
            limit = row.end;
            ++end;
        }
        const auto delta = "(static_cast<std::uint64_t>(" + guard.index + ") - " +
                           std::to_string(guard.first) + "ULL)";
        const auto bit = end == begin + 1 ? wordMask(std::uint64_t{1} << begin) :
            "(1ULL << (" + std::to_string(begin) + "U + " + delta + " / " + std::to_string(stride) + "ULL))";
        const auto term = "(" + delta + " < " + std::to_string(limit - guard.first) + "ULL ? " + bit + " : 0ULL)";
        if (++terms * 4 <= nodes.size()) {
            if (!mask.empty()) mask += " | ";
            mask += term;
        }
        if (end - begin >= 4) {
            if (!longRuns.empty()) longRuns += " | ";
            longRuns += term;
        } else {
            passthrough |= ((std::uint64_t{1} << (end - begin)) - 1) << begin;
        }
        begin = end;
    }
    // If irregular rows would exceed the term budget, keep their original
    // activity and test only regular stretches of four or more rows.
    if (terms * 4 > nodes.size()) {
        if (longRuns.empty()) return {};
        mask = wordMask(passthrough) + " | " + longRuns;
    }
    return other.empty() ? mask : "((" + other + ") ? ~0ULL : (" + mask + "))";
}

std::string sharedByteMasks(const SharedCall& call, std::size_t begin, std::size_t count, const Shape& shape,
                            std::span<const partition::NodeId> nodes)
{
    const auto id = std::to_string(call.group);
    const auto chunk = [&](std::size_t bytes, const std::string& offset, const std::string& row) {
        return "if (const auto grh_bits = takeByteActivity<" + std::to_string(bytes) + ">(" + offset + "))\n"
               "    compute_shared_mask_" + id + "(grh_bits, kSharedParams_" + id + " + " + row +
               (call.usesAgain ? ", again);\n" : ");\n");
    };
    const auto full = count / 8 * 8;
    std::string result;
    if (const auto first = shape.privateWrites.find(nodes.front());
        first != shape.privateWrites.end() && !first->second.index.empty()) {
        for (std::size_t offset = 0; offset < count; offset += 8) {
            const auto bytes = std::min<std::size_t>(8, count - offset);
            const auto index = std::to_string(begin + offset);
            const auto row = std::to_string(call.row + offset * 8);
            const auto mask = writeRangeMask(shape, nodes.subspan(offset * 8, bytes * 8));
            if (mask.empty()) {
                result += chunk(bytes, index, row);
                continue;
            }
            result += "if (const auto grh_live = takeByteActivity<" + std::to_string(bytes) + ">(" + index +
                      ")) {\n    if (const auto grh_bits = grh_live & (" + mask + "))\n"
                      "        compute_shared_mask_" + id + "(grh_bits, kSharedParams_" + id + " + " + row +
                      (call.usesAgain ? ", again);\n}\n" : ");\n}\n");
        }
        return result;
    }
    if (full > 8) {
        result = "for (unsigned grh_offset = 0; grh_offset < " + std::to_string(full) +
                 "U; grh_offset += 8) {\n" + chunk(8, std::to_string(begin) + "U + grh_offset",
                     std::to_string(call.row) + "U + grh_offset * 8U") + "}\n";
    } else if (full) {
        result = chunk(8, std::to_string(begin), std::to_string(call.row));
    }
    if (count != full)
        result += chunk(count - full, std::to_string(begin + full), std::to_string(call.row + full * 8));
    return result;
}

void addGsimByteCompute(Skeleton& model, const core::Graph& graph, const partition::Schedule& schedule, Shape& shape,
                       const SkeletonOptions& options, std::size_t threads)
{
    const bool provenance = model.provenanceGraph != nullptr;
    const auto bytes = (schedule.compute.size() + 7) / 8;
    constexpr std::size_t bytesPerWord = activityWordBits / 8;
    const auto words = (bytes + bytesPerWord - 1) / bytesPerWord;
    std::vector<SharedGroup> sharedHelpers;
    std::vector<std::vector<ModelFunction>> outlinedHelpers(bytes);
    Code groups(bytes);
    std::vector<std::string_view> gates(bytes);
    struct ByteHeader {
        bool hasTop = false;
        bool uniform = false;
        std::string normal;
        std::string onEvent;
    };
    std::vector<ByteHeader> headers(bytes);
    const auto nodeBudget = options.gsimByteNodeBudget;
    const auto batchBudget = options.gsimByteBatchBudget;
    const bool share = !provenance && !options.dynamicCounts && !shape.activity.perfCounters && !model.sampleState;
    std::vector<Code> bodies(schedule.compute.size());
    std::vector<SharedBody> candidates(share ? bodies.size() : 0);
    simplify::parallelFor(words, threads, [&](std::size_t word) {
        plan::InlineBudget inlineBudget(options.inlineLimits && !options.dynamicCounts);
        const auto end = std::min((word + 1) * activityWordBits, bodies.size());
        for (auto slot = word * activityWordBits; slot < end; ++slot) {
            const auto node = schedule.compute[slot];
            const bool small = options.dynamicCounts || options.inlineLimits ?
                plan::isSmallComputeNode(shape, node, !options.dynamicCounts) : shape.nodeSegments[node].ends.empty();
            auto origin = nodeOrigin(schedule, node, provenance);
            auto& local = bodies[slot];
            auto& functions = outlinedHelpers[slot / 8];
            if (share && shape.activity.eventTwoLayer && node < shape.activity.nodePublications.size() &&
                shape.nodeSegments[node].ends.empty()) {
                reduceConstantChanges(shape, node, slot);
                compactBytePublications(graph, schedule.nodes[node], shape.activity.nodePublications[node],
                                        shape.nodes[node], slot);
            }
            local = takeComputeBody(functions, shape, node, options.dynamicCounts,
                                    options.maxFunctionOps, provenance, origin);
            std::size_t size = 0;
            for (const auto& statement : local) size += statement.code.size() + 1;
            const bool inlineBody = small && (options.dynamicCounts || size <= nodeBudget) && inlineBudget.fits(local);
            if (share && shape.nodeSegments[node].ends.empty()) {
                if (!schedule.mtasks) candidates[slot] = parseSharedBody(local);
                candidates[slot].outlined = !inlineBody;
            } else if (!inlineBody) {
                const auto call = addByteNode(functions, node, std::move(local), origin);
                local = {ModelStatement{"            " + call, origin}};
            }
        }
    });
    const bool parallel = schedule.mtasks.has_value();
    const bool trackTopActive = shape.activity.parallel && shape.activity.eventTwoLayer &&
        shape.activity.gsimByteDispatch && !options.dynamicCounts && !shape.activity.perfCounters && !model.sampleState;
    std::map<std::string_view, std::size_t> uses;
    std::vector<bool> rare;
    std::vector<bool> chainOrdered;
    partition::MTaskOrder order;
    if ((parallel || trackTopActive) && !options.dynamicCounts) {
        rare.resize(schedule.compute.size());
        for (const auto& node : schedule.compute) {
            auto gates = batchPulseUnion(shape, std::span(&node, 1), true);
            if (gates)
                for (auto gate : *gates) ++uses[gate];
        }
        for (const auto& node : schedule.compute) {
            auto gates = batchPulseUnion(shape, std::span(&node, 1), true);
            rare[node] = !gates || std::ranges::any_of(*gates, [&](auto g) { return uses.at(g) <= sparseFanout; });
        }
    }
    if (parallel && !options.dynamicCounts) {
        const auto& tasks = schedule.mtasks->tasks;
        const auto taskCount = tasks.size();
        std::vector<bool> keepAll(taskCount, true), keepTop(taskCount), keepSparse(taskCount);
        for (const auto& task : tasks) {
            keepTop[task.id] = task.hasTop;
            keepSparse[task.id] = std::ranges::any_of(
                std::span(schedule.compute).subspan(task.slotBegin, task.slotCount),
                [&](auto n) { return static_cast<bool>(rare[n]); });
        }
        for (const auto* keep : {&keepAll, &keepTop, &keepSparse})
            order.include(partition::projectMTaskPredecessors(graph, schedule, *keep), *keep);
        std::vector<std::uint32_t> taskOfSlot(schedule.compute.size());
        for (const auto& task : tasks)
            std::fill_n(taskOfSlot.begin() + task.slotBegin, task.slotCount, task.id);
        const auto& end = shape.activity.taskEnd;
        chainOrdered.assign(bytes, false);
        std::vector<std::vector<std::uint32_t>> extPubs(bytes);
        const auto addPub = [&](partition::NodeId u, partition::NodeId v) {
            if (u == partition::noNode) return;
            const auto slot = shape.activity.slots[v];
            const auto byte = slot / 8;
            const auto source = end[shape.activity.slots[u]];
            if (end[byte * 8] < (byte + 1) * 8 || end[slot] == source) return;
            extPubs[byte].push_back(taskOfSlot[shape.activity.slots[u]]);
        };
        for (const auto& row : schedule.boundaries)
            if (row.producer != partition::noNode)
                for (const auto v : row.consumers) addPub(row.producer, v);
        for (const auto& state : schedule.states) {
            for (const auto writer : state.writers) {
                for (const auto v : state.readers) addPub(writer, v);
                for (const auto v : state.writers) addPub(writer, v);
            }
        }
        for (std::size_t b = 0; b < bytes; ++b) {
            if (end[b * 8] < (b + 1) * 8) continue;
            auto& pubs = extPubs[b];
            std::ranges::sort(pubs);
            pubs.erase(std::unique(pubs.begin(), pubs.end()), pubs.end());
            bool ok = true;
            for (std::size_t i = 1; ok && i < pubs.size(); ++i)
                for (std::size_t j = 0; ok && j < i; ++j)
                    ok = order.ordered(pubs[j], pubs[i]);
            chainOrdered[b] = ok;
        }
    }


    const auto relaxChainOrderedSync = [&](Code& code) {
        if (chainOrdered.empty()) return;
        constexpr std::string_view prefix = "Sync::or";
        constexpr std::string_view activePrefix = "(active_[";
        for (auto& statement : code) {
            auto& text = statement.code;
            for (std::size_t pos = 0; (pos = text.find(prefix, pos)) != std::string::npos;) {
                if (pos != 0 && (text[pos - 1] == ':' || std::isalnum(static_cast<unsigned char>(text[pos - 1])) ||
                                 text[pos - 1] == '_')) {
                    pos += prefix.size();
                    continue;
                }
                const auto open = text.find(activePrefix, pos + prefix.size());
                const auto tail = std::string_view(text).substr(pos + prefix.size(),
                    open == std::string::npos ? 0 : open - (pos + prefix.size()));
                if (open == std::string::npos || (tail != "Byte" && tail != "BackwardByte")) {
                    pos += prefix.size();
                    continue;
                }
                std::size_t byte = 0;
                ByteLine cursor{std::string_view(text).substr(open + activePrefix.size())};
                if (cursor.number(byte) && cursor.take("],") && byte < chainOrdered.size() && chainOrdered[byte]) {
                    constexpr std::string_view localSync = "grh_runtime::Sync<false>::or";
                    text.replace(pos, prefix.size(), localSync);
                    pos += localSync.size();
                } else {
                    pos += prefix.size();
                }
            }
        }
    };
    if (!chainOrdered.empty()) {
        for (auto& local : bodies) relaxChainOrderedSync(local);
        for (auto& group : outlinedHelpers)
            for (auto& fn : group)
                relaxChainOrderedSync(fn.statements);
    }
    PublicationPlanes planes;
    if (share && parallel) {
        planes = separatePublishers(model, schedule, shape.activity, order, bodies, outlinedHelpers);
        simplify::parallelFor(bodies.size(), threads, [&](std::size_t slot) {
            if (!shape.nodeSegments[schedule.compute[slot]].ends.empty()) return;
            const bool outlined = candidates[slot].outlined;
            candidates[slot] = parseSharedBody(bodies[slot]);
            candidates[slot].outlined = outlined;
        });
    }
    auto calls = shareBodies(model, shape, schedule.compute, candidates, sharedHelpers, chainOrdered);
    for (std::size_t slot = 0; slot < candidates.size(); ++slot) {
        if (!candidates[slot].outlined || calls[slot].group != partition::noNode) continue;
        auto& local = bodies[slot];
        const auto call = addByteNode(outlinedHelpers[slot / 8], schedule.compute[slot], std::move(local), {});
        local = {"            " + call};
    }
    const auto append = [provenance](ModelStatement& out, const ModelStatement& statement, std::size_t& line) {
        if (provenance && statement.origin) out.sites.push_back({line, statement.origin});
        for (const auto& site : statement.sites) out.sites.push_back({line + site.line, site.origin});
        out.code += statement.code;
        out.code += '\n';
        if (provenance) line += 1 + std::ranges::count(statement.code, '\n');
    };
    const auto makeByte = [&](std::size_t begin, std::size_t count) {
        const auto byte = begin / 8;
        const auto bitBegin = begin % 8;
        headers[byte] = {};
        gates[byte] = {};
        groups[byte] = ModelStatement{};
        const auto nodes = std::span(schedule.compute).subspan(begin, count);
        const auto layout = plan::planComputeWord(shape, nodes, options);
        const bool uniform = layout.masks.size() == 1;
        auto& header = headers[byte];
        header.uniform = uniform;
        if (share && !bitBegin)
            planSparseByte(graph, schedule, begin, std::span(calls).subspan(begin, count),
                           std::span(candidates).subspan(begin, count));
        header.hasTop = layout.masks.contains("true");
        if (uniform && !header.hasTop) gates[byte] = shape.nodeGates[nodes.front()];
        const auto makeHeader = [&](bool onEvent) {
            std::string eligible;
            for (const auto& [gate, mask] : layout.masks) {
                if (!eligible.empty()) eligible += " | ";
                const auto bits = std::to_string(mask << bitBegin) + "U";
                if (uniform || gate == "true") eligible += bits;
                else eligible += (onEvent ? "((" : "((has_event && (") + gate +
                                 (onEvent ? ") ? " : ")) ? ") + bits + " : 0U)";
            }
            return "{\n    [[maybe_unused]] const auto eligibleByte = static_cast<std::uint8_t>(" +
                   eligible + ");\n";
        };
        header.normal = makeHeader(false);
        if (!options.dynamicCounts && !uniform && !header.hasTop) header.onEvent = makeHeader(true);

        const auto active = "active_[" + std::to_string(byte) + "]";
        auto& group = groups[byte];
        group.origin = nodeOrigin(schedule, nodes.front(), provenance);
        std::size_t line = 2; // The two header lines are inserted after choosing the batch.
        const auto emit = [&](ModelStatement statement) { append(group, statement, line); };
        const std::string access = parallel && count == 8
            ? "grh_runtime::Sync<false>" : "Sync";
        emit("    const auto activeByte = " + access + "::loadByte(" + active + ");");
        if (options.dynamicCounts) {
            emit("    ++grh_count_scanned_words_;");
            emit("    grh_count_nonempty_words_ += activeByte != 0;");
        }
        const std::string selected = uniform && bitBegin == 0 && count == 8 ? "activeByte" :
            "static_cast<std::uint8_t>(activeByte & eligibleByte)";
        emit("    if (__builtin_expect(" + selected + " != 0, 0)) {");
        emit("        auto pendingByte = " + selected + ";");
        emit("        " + access + "::clearByte(" + active + ", eligibleByte);");
        if (options.dynamicCounts) emit("        ++grh_count_eligible_words_;");
        for (std::size_t bit = 0; bit < count; ++bit) {
            const auto node = nodes[bit];
            const auto slot = begin + bit;
            if (share && calls[slot].group != partition::noNode) {
                const auto& call = calls[slot];
                if (!call.run) continue;
                if (call.run > 1 || call.sparseMask) {
                    // This helper consumes a snapshot of just these rows.
                    // Never prefilter a helper that can update pendingByte.
                    const auto filter = call.run >= 4 && !call.usesPending && shape.activity.eventTwoLayer ?
                        writeRangeMask(shape, nodes.subspan(bit, call.run)) : std::string{};
                    emit(call.dispatch(bitBegin + bit, filter));
                    bit += call.run - 1;
                    continue;
                }
                if (!candidates[slot].outlined && candidates[slot].key.size() < 1200)
                    calls[slot].group = partition::noNode;
                else
                    bodies[slot] = {call.dispatch(bitBegin + bit)};
            }
            auto origin = nodeOrigin(schedule, node, provenance);
            emit({"        if ((pendingByte & " + std::to_string(1U << (bitBegin + bit)) + "U) != 0) {", origin});
            if (shape.activity.perfCounters) emit("            " + shape.activity.countPerf("computeBatchExecCount"));
            for (const auto& statement : bodies[slot]) append(group, statement, line);
            emit("        }");
        }
        emit("    }");
        emit("}");
    };
    simplify::parallelFor(bytes, threads, [&](std::size_t byte) {
        const auto begin = byte * 8;
        const auto end = std::min(begin + 8, schedule.compute.size());
        // Shared boundary bytes are emitted once per owner below.
        if (!parallel || (end - begin == 8 && shape.activity.taskEnd[begin] >= end))
            makeByte(begin, end - begin);
    });
    // Keep aligned words intact when the operation limit permits. A single
    // indivisible word may exceed the source budget.
    if (!parallel) candidates.clear();
    const auto batchSize = std::min<std::size_t>(options.maxFunctionOps, 256);
    const auto forward = share && shape.activity.eventTwoLayer ? firstForwardByte(schedule, shape) :
                                                                std::vector<std::size_t>{};
    std::vector<ThreadSequence> sequences(model.simThreads);
    // Keep each worker's instruction stream contiguous in archive order.
    std::vector<std::vector<ModelFunction>> batches(model.simThreads);
    std::size_t taskIndex = 0;
    for (std::size_t begin = 0; begin < bytes;) {
        const auto* task = parallel ? &schedule.mtasks->tasks.at(taskIndex) : nullptr;
        const auto first = task ? task->slotBegin : 0;
        const auto stopSlot = task ? first + task->slotCount : schedule.compute.size();
        const auto stopByte = (stopSlot + 7) / 8;
        if (task && begin == first / 8) {
            if (first % 8) makeByte(first, std::min(stopSlot - first, 8 - first % 8));
            if (stopSlot % 8 && (first % 8 == 0 || first / 8 != stopSlot / 8))
                makeByte(stopSlot / 8 * 8, stopSlot % 8);
        }
        const auto limit = std::min(stopByte, begin + batchSize);
        auto end = begin;
        std::size_t size = 0;
        while (end < limit) {
            auto next = std::min(stopByte, (end / bytesPerWord + 1) * bytesPerWord);
            if (next > limit && end != begin) break;
            next = std::min(next, limit);
            for (auto i = end; i < next; ++i) size += headers[i].normal.size() + groups[i].code.size();
            if (size > batchBudget && end != begin) break;
            end = next;
        }
        // Pulses are stable throughout Compute. Activity words can change under us.
        const auto start = std::max(first, begin * 8);
        const auto stop = std::min(stopSlot, end * 8);
        const bool aligned = !options.dynamicCounts && start % activityWordBits == 0 &&
                             (!parallel || stop % activityWordBits == 0);
        const bool same = aligned && std::all_of(gates.begin() + begin, gates.begin() + end,
            [&](auto gate) { return gate == gates[begin]; });
        const bool uniformGate = same && !gates[begin].empty();
        const bool hasTop = std::any_of(headers.begin() + begin, headers.begin() + end,
            [](const auto& header) { return header.hasTop; });
        const bool allGated = !hasTop && (parallel || aligned);
        for (auto i = begin; i < end; ++i) {
            const auto& header = headers[i];
            if (share) {
                const auto& first = calls[std::max(i * 8, task ? task->slotBegin : 0)];
                auto stop = i;
                if (header.uniform && first.run == 8 && !first.usesPending) {
                    while (stop < end && headers[stop].uniform && gates[stop] == gates[i]) {
                        const auto& next = calls[stop * 8];
                        if (next.run != 8 || next.group != first.group || next.row != first.row + (stop - i) * 8)
                            break;
                        ++stop;
                    }
                }
                if (stop - i >= 2) {
                    auto& helper = sharedHelpers[first.group];
                    if (!forward.empty() && canTakeBytes(forward, i, stop)) {
                        helper.masked = true;
                        helper.wideMask |= stop - i > 4;
                        groups[i].code = sharedByteMasks(first, i, stop - i, shape,
                            std::span(schedule.compute).subspan(i * 8, (stop - i) * 8));
                    } else {
                        const auto id = std::to_string(first.group);
                        helper.bytes = true;
                        const auto start = std::to_string(i) + "U";
                        const auto span = std::to_string(stop - i);
                        const auto test = stop - i <= 32 ? "hasByteActivity<" + span + ">(" + start + ")" :
                            "hasByteActivitySpan(" + start + ", " + span + "U)";
                        groups[i].code = "if (__builtin_expect(" + test + ", 0)) {\n    compute_shared_bytes_" +
                            id + "(" + start + ", " + span + "U, kSharedParams_" + id + " + " +
                            std::to_string(first.row) + (first.usesAgain ? ", again);\n}\n" : ");\n}\n");
                    }
                    while (++i < stop) groups[i].code.clear();
                    --i;
                    continue;
                }
                for (auto slot = std::max(i * 8, task ? task->slotBegin : 0); slot < std::min(stopSlot, (i + 1) * 8);) {
                    const auto& call = calls[slot];
                    if (call.run && call.group != partition::noNode) {
                        auto& helper = sharedHelpers[call.group];
                        if (call.sparseMask) helper.sparse = true;
                        else if (call.run > 1) helper.masked = true;
                        else helper.single = true;
                    }
                    slot += call.run ? call.run : 1;
                }
            }
            groups[i].code.insert(0, allGated && !header.onEvent.empty() ? header.onEvent : header.normal);
        }
        const bool singleWord = same && end - begin == bytesPerWord;
        if (!singleWord) addByteGuards(groups, gates, begin, end, options.dynamicCounts, allGated, uniformGate, start, stop);
        Code batch(std::make_move_iterator(groups.begin() + begin), std::make_move_iterator(groups.begin() + end));
        auto origin = scaffold(firstOrigin(batch));
        const auto thread = task ? task->thread : 0;
        auto& sequence = sequences[thread];
        const auto name = "p_compute_batch_" + std::to_string(thread) + "_" + std::to_string(sequence.size());
        const bool again = usesVariable(batch, "again");
        const bool event = usesVariable(batch, "has_event");
        if (again) {
            batch.insert(batch.begin(), "bool again = false;");
            batch.emplace_back("return again;");
        }
        addFunction(batches[thread], again ? "bool" : "void", name, event ? "bool has_event" : "", std::move(batch),
                    false, {}, {}, origin);
        const auto firstWord = begin / bytesPerWord;
        const auto endWord = (end + bytesPerWord - 1) / bytesPerWord;
        std::string call;
        const bool wideGuard = aligned;
        if (!wideGuard && !options.dynamicCounts && end - begin >= bytesPerWord)
            call = "if (taskActive<" + std::to_string(start) + ", " + std::to_string(stop) + ">()) ";
        if (again) call += "again |= ";
        call += name;
        std::optional<Pulses> pulses;
        if (allGated)
            pulses = batchPulseUnion(shape, std::span(schedule.compute).subspan(start, stop - start), uniformGate);
        auto& batchStep = sequence.emplace_back(firstWord, endWord, wideGuard, singleWord, std::move(pulses),
                                                call + (event ? "(true);" : "();"), origin);
        if (hasTop || (options.dynamicCounts && !parallel))
            batchStep.topInvocation = call + (event ? "(false);" : "();");
        batchStep.task = taskIndex;
        if (!rare.empty()) {
            batchStep.sparse = std::ranges::any_of(std::span(schedule.compute).subspan(start, stop - start),
                                                   [&](auto n) { return static_cast<bool>(rare[n]); });
        }
        begin = end;
        if (task && stop == stopSlot) {
            ++taskIndex;
            if (stopSlot != schedule.compute.size()) begin = stopSlot / 8;
        }
    }
    for (auto& batch : batches) appendFunctions(model.functions, std::move(batch));
    emitEventDispatch(graph, model, sequences, schedule, uses, shape, trackTopActive, planes);
    addFunction(model.functions, "bool", "p_compute", "bool has_event",
                {"return has_event ? p_compute_event() : p_compute_top();"});
    emitSharedHelpers(model, sharedHelpers);
    for (auto& group : outlinedHelpers) appendFunctions(model.functions, std::move(group));
}

} // namespace

namespace skeleton_detail {

void addInput(Skeleton& model, Shape& shape, std::size_t maxOps)
{
    const bool trackTopActive = shape.activity.parallel && shape.activity.eventTwoLayer &&
        shape.activity.gsimByteDispatch && !model.dynamicCounts && !shape.activity.perfCounters && !model.sampleState;
    if (trackTopActive) {
        for (auto& statement : shape.input) {
            auto& code = statement.code;
            if (code.find("active_[") == std::string::npos &&
                code.find("activate") == std::string::npos &&
                code.find("setActive(") == std::string::npos)
                continue;
            if (statement.servedValue.valid() && code.ends_with("}\n}\n"))
                code.insert(code.size() - 4, "may_have_top_active_ = true;\n");
            else
                code += "may_have_top_active_ = true;\n";
        }
    }
    addPhase(model.functions, "p_input", shape.input, maxOps, model.provenanceGraph);
}

void addEvent(Skeleton& model, Shape& shape, std::size_t maxOps)
{
    addCone(model.functions, "p_event", shape.event, shape.eventBlockEnds, maxOps,
            model.provenanceGraph, &shape.activity);
}

void addOutput(Skeleton& model, Shape& shape, std::size_t maxOps)
{
    if (shape.activity.incrementalOutput()) {
        addCone(model.functions, "p_output", shape.output, shape.outputBlockEnds, maxOps,
                model.provenanceGraph, nullptr, "output_dirty_");
        std::vector<std::size_t> ends;
        for (std::size_t begin = 0; begin < shape.afterOutput.size(); begin += maxOps)
            ends.push_back(std::min(begin + maxOps, shape.afterOutput.size()));
        addCone(model.functions, "p_output_effects", shape.afterOutput, ends, maxOps,
                model.provenanceGraph, nullptr, "output_port_dirty_");
        return;
    }
    if (!model.activityDrivenOutputs || !shape.output.empty())
        addCone(model.functions, "p_output", shape.output, shape.outputBlockEnds, maxOps, model.provenanceGraph);
    if (!model.activityDrivenOutputs || !shape.afterOutput.empty())
        addPhase(model.functions, "p_output_effects", shape.afterOutput, maxOps, model.provenanceGraph);
}

// A later word can become active during this scan. Reload the live index
// after every word, filtering out the prefix reserved for the next round.
void indexWordRun(Code& dispatch, std::size_t begin, std::size_t end, bool count)
{
    const auto base = begin / activityWordBits;
    const auto index = "nonempty_[" + std::to_string(base) + "]";
    const auto mask = (~uint64_t{0} << (begin % activityWordBits)) &
                      (~uint64_t{0} >> (activityWordBits - 1 - (end - 1) % activityWordBits));
    std::string prefix = "{\nstd::uint64_t remainingWords = " + wordMask(mask) + ";\n";
    if (count)
        prefix += "grh_count_scanned_words_ += " + std::to_string(end - begin) + ";\n";
    prefix += "while (const auto readyWords = " + index + " & remainingWords) {\n"
              "    const auto wordBit = __builtin_ctzll(readyWords);\n"
              "    const auto selectedWord = std::uint64_t{1} << wordBit;\n"
              "    remainingWords &= ~(selectedWord | (selectedWord - 1));\n";
    if (count)
        prefix += "    ++grh_count_nonempty_words_;\n";
    prefix += "    switch (wordBit) {\n";
    for (auto word = begin; word < end; ++word) {
        auto& code = dispatch[word].code;
        code = "    case " + std::to_string(word % activityWordBits) + ": {\n" + code + "\n        break;\n    }";
    }
    dispatch[begin].code.insert(0, prefix);
    dispatch[end - 1].code += "\n    }\n    if (!active_[" + std::to_string(base * activityWordBits) +
                              " + wordBit]) " + index + " &= ~selectedWord;\n}\n}";
}

void indexStraightRun(Code& dispatch, std::size_t begin, std::size_t end, bool count)
{
    const auto index = "nonempty_[" + std::to_string(begin / activityWordBits) + "]";
    for (auto first = begin; first < end;) {
        const auto last = plan::straightGroupEnd(first, end);
        std::uint64_t group = 0;
        // Use the live index before each word. Earlier bodies can wake a
        // later word, and earlier words must leave their new bits pending.
        for (auto word = first; word < last; ++word) {
            const auto bit = std::uint64_t{1} << (word % activityWordBits);
            group |= bit;
            auto& code = dispatch[word].code;
            std::string prefix = "if (" + index + " & " + wordMask(bit) + ") {\n";
            if (count)
                prefix += "    ++grh_count_nonempty_words_;\n";
            code.insert(0, prefix);
            code += "\n    if (!active_[" + std::to_string(word) + "]) " + index + " &= ~" + wordMask(bit) + ";\n}";
        }
        if (last - first > 1) {
            dispatch[first].code.insert(0, "if (" + index + " & " + wordMask(group) + ") {\n");
            dispatch[last - 1].code += "\n}";
        }
        first = last;
    }
    if (count)
        dispatch[begin].code.insert(0, "grh_count_scanned_words_ += " + std::to_string(end - begin) + ";\n");
}

void addCompute(Skeleton& model, const core::Graph& graph, const partition::Schedule& schedule, Shape& shape,
                const SkeletonOptions& options, std::size_t threads)
{
    for (partition::NodeId node = 0; node < shape.nodeSegments.size(); ++node) {
        const auto& segments = shape.nodeSegments[node];
        if (segments.fields.empty()) continue;
        auto declaration = "struct " + computeFrame(node) + " {\n";
        for (const auto& field : segments.fields) declaration += "    " + field + "\n";
        model.declarations.push_back(declaration + "};");
    }
    if (shape.activity.gsimByteDispatch) {
        addGsimByteCompute(model, graph, schedule, shape, options, threads);
        return;
    }
    const auto words = schedule.compute.size() / activityWordBits +
        (schedule.compute.size() % activityWordBits != 0);
    const bool eventTwoLayer = shape.activity.eventTwoLayer;
    const auto flag = continuationFlag(shape.activity);
    std::vector<std::vector<ModelFunction>> code(words);
    Code dispatch(words);
    std::vector<std::string_view> wordGates(eventTwoLayer ? words : 0);
    using Scan = plan::ComputeWord::Scan;
    simplify::parallelFor(words, threads, [&](std::size_t word) {
        const auto begin = word * activityWordBits;
        const auto count = std::min(activityWordBits, schedule.compute.size() - begin);
        const auto nodes = std::span(schedule.compute).subspan(begin, count);
        const auto active = "active_[" + std::to_string(word) + "]";
        const auto name = "compute_word_" + std::to_string(word);
        const auto layout = plan::planComputeWord(shape, nodes, options);
        const bool domainGuard = eventTwoLayer && layout.masks.size() == 1 && !layout.masks.contains("true");
        if (domainGuard) wordGates[word] = shape.nodeGates[nodes.front()];
        const std::string indent = domainGuard ? "    " : "";
        std::string eligible;
        std::string eventMasks;
        for (const auto& [gate, mask] : layout.masks) {
            const bool fixed = domainGuard || gate == "true";
            auto& masks = eventTwoLayer && !fixed ? eventMasks : eligible;
            if (!masks.empty()) masks += " | ";
            masks += fixed ? wordMask(mask) : "((" + gate + ") ? " + wordMask(mask) + " : 0ULL)";
        }
        if (!eventMasks.empty()) {
            if (!eligible.empty()) eligible += " | ";
            eligible += "(has_event ? (" + eventMasks + ") : 0ULL)";
        }
        const auto call = [&](std::string body) {
            if (!options.dynamicCounts || !eventTwoLayer)
                return body;
            return "{ ++grh_count_eligible_words_; " + body + " }";
        };
        if (layout.scan == Scan::LocalSwitch) {
            const bool gated = layout.gated && !(domainGuard && count == activityWordBits);
            addSwitchComputeWord(code[word], nodes, shape, active, name, gated, layout.inlineLimits,
                                 options.maxFunctionOps, schedule, model.provenanceGraph,
                                 options.activityWordDispatch);
            dispatch[word] = gated
                ? indent + "if (const auto eligible = " + eligible + "; const auto pending = " + active + " & eligible)\n"
                  + indent + "    " + call(flag + " |= " + name + "(pending, eligible);")
                : indent + "if (const auto pending = " + active + ")\n"
                  + indent + "    " + call(flag + " |= " + name + "(pending);");
        } else {
            if (layout.scan == Scan::Straight)
                addStraightComputeWord(code[word], nodes, shape, active, name, options.dynamicCounts,
                                       options.maxFunctionOps, schedule, model.provenanceGraph);
            else
                addLegacyComputeWord(code[word], nodes, shape, active, name,
                                     layout.inlineLimits, options.maxFunctionOps,
                                     schedule, model.provenanceGraph, options.activityWordDispatch);
            dispatch[word] = indent + "if (const auto eligible = " + eligible + "; " + active + " & eligible)\n"
                             + indent + "    " + call(name + "(eligible, " + flag + ");");
        }
    });
    for (auto& batch : code)
        appendFunctions(model.functions, std::move(batch));
    const auto computeParameters = std::string(eventTwoLayer ? "bool has_event, bool& " : "bool& ") + flag;
    const auto computeArguments = eventTwoLayer ? "has_event, " + flag : flag;
    // Each event word can carry a separate predicate for every activity bit.
    const auto dispatchBudget = eventTwoLayer ? std::min<std::size_t>(options.maxFunctionOps, 256)
                                              : options.maxFunctionOps;
    // Detector pulses are stable throughout Compute. Keep one statement per word
    // so that splitBody closes every run in the same leaf batch that opened it.
    for (std::size_t word = 0; word < wordGates.size();) {
        const auto& gate = wordGates[word];
        auto end = word + 1;
        while (end < words && end % dispatchBudget && end % activityWordBits && wordGates[end] == gate)
            ++end;
        if (shape.activity.indexedWords()) {
            if (options.dispatch == ComputeDispatch::Straight)
                indexStraightRun(dispatch, word, end, options.dynamicCounts);
            else
                indexWordRun(dispatch, word, end, options.dynamicCounts);
        } else if (options.dynamicCounts) {
            dispatch[word].code.insert(0, "++grh_count_scanned_words_;\ngrh_count_nonempty_words_ += active_[0] != 0;\n");
        }
        if (!gate.empty()) {
            dispatch[word].code.insert(0, "if (has_event && (" + std::string(gate) + ")) {\n");
            dispatch[end - 1].code += "\n}";
        }
        word = end;
    }
    auto body = splitBody(model.functions, "p_compute", computeParameters, computeArguments, "",
                          std::move(dispatch), dispatchBudget);
    body.insert(body.begin(), "bool " + flag + " = false;");
    body.push_back("return " + flag + ";");
    addFunction(model.functions, "bool", "p_compute", eventTwoLayer ? "bool has_event" : "",
                std::move(body));
}

void addNba(Skeleton& model, Shape& shape, const SkeletonOptions& options,
            std::size_t threads)
{
    const auto flag = continuationFlag(shape.activity);
    const bool eventTwoLayer = shape.activity.eventTwoLayer;
    const auto parameters = std::string(eventTwoLayer ? "[[maybe_unused]] bool has_event, bool& " : "bool& ") + flag;
    const auto arguments = eventTwoLayer ? "has_event, " + flag : flag;
    std::vector<std::vector<ModelFunction>> code(shape.nba.size());
    simplify::parallelFor(shape.nba.size(), threads, [&](std::size_t i) {
        if (shape.nba[i].empty()) return;
        const auto name = "nba_state_" + std::to_string(i);
        if (eventTwoLayer) {
            auto body = takeCode(shape.nba[i], model.provenanceGraph);
            body = splitBody(code[i], name, parameters, arguments, "", std::move(body), options.maxFunctionOps);
            auto origin = scaffold(firstOrigin(body));
            addFunction(code[i], "void", name, parameters, std::move(body), false, {}, {}, std::move(origin));
        } else {
            addPhase(code[i], name, shape.nba[i], options.maxFunctionOps, model.provenanceGraph, true);
        }
    });
    Code dispatch;
    for (std::size_t i = 0; i < code.size(); ++i) {
        if (code[i].empty()) continue;
        dispatch.emplace_back("nba_state_" + std::to_string(i) + "(" + arguments + ");",
                              scaffold(firstOrigin(code[i].front().statements)));
        appendFunctions(model.functions, std::move(code[i]));
    }
    auto body = splitBody(model.functions, "p_nba", parameters, arguments, "",
                          std::move(dispatch), options.maxFunctionOps);
    body.insert(body.begin(), "bool " + flag + " = false;");
    if (eventTwoLayer && shape.activity.observableEventPulses)
        body.push_back("need_event_ |= has_event;");
    body.push_back("return " + flag + ";");
    addFunction(model.functions, "bool", "p_nba",
                eventTwoLayer ? "bool has_event" : "", std::move(body));
}

void addFixedPoints(Skeleton& model, Shape& shape, const SkeletonOptions& options,
                    std::size_t threads)
{
    std::vector<std::vector<ModelFunction>> code(shape.fixedPoints.size());
    simplify::parallelFor(shape.fixedPoints.size(), threads, [&](std::size_t i) {
        auto& fix = shape.fixedPoints[i];
        const auto iteration = fix.name + "_iteration";
        addPhase(code[i], iteration, fix.body, options.maxFunctionOps, model.provenanceGraph, true);
        addFunction(code[i], "void", fix.name, "", {
            "grh_runtime::fixedPoint(" + std::to_string(options.maxFixedPointRounds) + ", " +
                fix.diagnostic + ", [this] {",
            "    bool changed = false;",
            "    " + iteration + "(changed);",
            "    return changed;",
            "});"
        });
    });
    for (auto& batch : code)
        appendFunctions(model.functions, std::move(batch));
}

void addPublicApi(Skeleton& model, Shape& shape, const SkeletonOptions& options)
{
    model.publicMembers.push_back(model.className + "();");
    model.publicMembers.push_back("~" + model.className + "();");
    model.publicMembers.push_back(model.className + "(const " + model.className + "&) = delete;");
    model.publicMembers.push_back(model.className + "& operator=(const " + model.className + "&) = delete;");
    model.publicMembers.push_back(
        "struct PerfCounters {\n"
        "    std::uint64_t evalCount{}, round1Count{}, round2Count{}, totalRoundCount{};\n"
        "    std::uint64_t computeBatchExecCount{}, commitBatchExecCount{};\n"
        "    std::uint64_t touchedScalarStateCount{}, touchedWriteCount{};\n"
        "    std::uint64_t commitEnableWordSkips{}, commitShadowExecCount{};\n"
        "};");
    if (shape.activity.perfCounters) model.privateMembers.push_back("PerfCounters perf_{};");
    if (model.simThreads > 1)
        model.privateMembers.emplace_back("grh_runtime::ThreadPool mt_pool_{" + std::to_string(model.simThreads) + "};");
    constexpr std::string_view filePrefix = "grhsim_";
    model.privateMembers.push_back("grh_runtime::Runtime runtime_{\"" +
                                   model.fileStem.substr(filePrefix.size()) + "\"};");
    addPhase(model.functions, "initialize_storage", shape.initialize, options.maxFunctionOps,
             model.provenanceGraph);
    Code wake;
    if (shape.activity.gsimByteDispatch) {
        for (auto& line : shape.initializeBytes) wake.emplace_back(std::move(line));
    } else {
        wake.emplace_back("active_.fill(~std::uint64_t{0});");
    }
    if (shape.activity.eventTwoLayer) wake.emplace_back("need_event_ = true;");
    if (shape.activity.eventBlockCount) wake.emplace_back(shape.activity.dirtyAllEvents());
    const bool trackTopActive = shape.activity.parallel && shape.activity.eventTwoLayer &&
        shape.activity.gsimByteDispatch && !options.dynamicCounts && !shape.activity.perfCounters && !model.sampleState;
    if (trackTopActive) wake.emplace_back("may_have_top_active_ = true;");
    if (shape.activity.incrementalOutput()) {
        wake.emplace_back("need_output_ = true;");
        if (shape.activity.outputBlockCount)
            wake.emplace_back(dirtyAll("output_dirty_", shape.activity.outputBlockCount));
        if (shape.activity.afterOutputBatchCount)
            wake.emplace_back(dirtyAll("output_port_dirty_", shape.activity.afterOutputBatchCount));
    }
    if (shape.activity.indexedWords()) {
        wake.emplace_back("nonempty_.fill(~std::uint64_t{0});");
        if (const auto bits = shape.activity.slots.size() % activityWordBits)
            wake.emplace_back("active_.back() = " + wordMask((uint64_t{1} << bits) - 1) + ";");
    }
    Code init;
    if (model.backdoor) {
        // Only schedule work. Resetting storage or detector history would lose the write.
        model.privateMembers.push_back("bool grh_backdoor_ready_ = false;");
        if (model.snapshot) model.snapshotFields.push_back("grh_backdoor_ready_");
        init.emplace_back("grh_backdoor_ready_ = false;");
        auto dirty = wake;
        if (model.backdoor->deferredOutputs)
            dirty.emplace_back(dirtyAll("grh_output_dirty_", model.backdoor->deferredOutputs));
        addFunction(model.functions, "void", "backdoor_mark_all_dirty", "", std::move(dirty));
    }
    init.emplace_back("runtime_.reset();");
    if (shape.activity.perfCounters) init.emplace_back("perf_ = {};");
    std::move(wake.begin(), wake.end(), std::back_inserter(init));
    init.emplace_back("initialize_storage();");
    if (options.dynamicCounts) {
        init.push_back("grh_count_exec_.fill(0);");
        init.push_back("grh_count_changed_.fill(0);");
        init.push_back("grh_count_attempts_ = grh_count_transitions_ = 0;");
        model.privateMembers.push_back(shape.activity.parallel ?
            "std::atomic<std::uint64_t> grh_count_scanned_words_{}, grh_count_nonempty_words_{}, grh_count_eligible_words_{};" :
            "std::uint64_t grh_count_scanned_words_{}, grh_count_nonempty_words_{}, grh_count_eligible_words_{};");
        init.push_back("grh_count_scanned_words_ = grh_count_nonempty_words_ = grh_count_eligible_words_ = 0;");
        model.privateMembers.push_back("std::uint64_t grh_count_event_blocks_{}, grh_count_event_total_{};");
        init.push_back("grh_count_event_blocks_ = grh_count_event_total_ = 0;");
    }
    if (model.sampleState) {
        if (model.simThreads > 1) model.privateMembers.push_back("std::mutex sample_mutex_;");
        model.privateMembers.push_back("grh_sampling::Runtime grh_sample_;");
        init.push_back("grh_sample_.reset();");
    }
    addFunction(model.functions, "void", "init", "", std::move(init), true);
    // Shadow bits are produced only by Compute and drained in the same branch.
    // A resample alone cannot wake top slots if clearing a pulse is unobservable.
    const bool skipIdleResample = shape.activity.eventTwoLayer && !shape.activity.observableEventPulses &&
        !options.dynamicCounts && !shape.activity.perfCounters && !model.sampleState &&
        std::ranges::all_of(shape.nba, [](const auto& list) {
            return std::ranges::all_of(list, [](const auto& s) { return s.code.find("has_event") != std::string::npos; });
        });
    Code eval;
    if (model.backdoor) eval.emplace_back("grh_backdoor_ready_ = false;");
    eval.emplace_back("runtime_.beginEval();");
    if (shape.activity.perfCounters) eval.emplace_back("++perf_.evalCount;");
    eval.emplace_back("p_input();");
    if (model.simThreads > 1) eval.emplace_back("grh_runtime::ThreadPool::Session grh_session(mt_pool_);");
    if (skipIdleResample) eval.emplace_back("bool prev_again = true;");
    eval.emplace_back("for (std::size_t round = 0; round < " + std::to_string(options.maxEvalRounds) + "; ++round) {");
    if (shape.activity.perfCounters) {
        eval.emplace_back("    perf_.round1Count += round == 0;");
        eval.emplace_back("    perf_.round2Count += round == 1;");
        eval.emplace_back("    ++perf_.totalRoundCount;");
    }
    if (shape.activity.eventTwoLayer) {
        eval.insert(eval.end(), {
            "    bool has_event = false;",
            "    if (need_event_) {",
            "        need_event_ = false;",
            "        has_event = p_event();",
            "    }",
        });
        if (skipIdleResample) {
            eval.insert(eval.end(), {
                "    bool again = false;",
                "    if (prev_again || has_event) {",
                "        again = p_compute(has_event);",
                "        again |= p_nba(has_event);",
                "    }"
            });
        } else {
            eval.insert(eval.end(), {"    bool again = p_compute(has_event);", "    again |= p_nba(has_event);"});
        }
        eval.emplace_back("    if (!again && !need_event_) {");
    } else {
        eval.insert(eval.end(), {
            "    p_event();",
            shape.activity.preciseRoundContinuation ? "    const bool computeAgain = p_compute();" :
                                                      "    const bool computeChanged = p_compute();",
            "    const bool nbaChanged = p_nba();",
            shape.activity.preciseRoundContinuation ? "    if (!computeAgain && !nbaChanged) {" :
                                                      "    if (!computeChanged && !nbaChanged) {",
        });
    }
    if (shape.activity.incrementalOutput()) {
        eval.insert(eval.end(), {
            "        if (need_output_) {",
            "            need_output_ = false;",
            "            p_output();",
            "            p_output_effects();",
            "        }"
        });
    } else {
        if (!model.activityDrivenOutputs || !shape.output.empty())
            eval.push_back("        p_output();");
        if (!model.activityDrivenOutputs || !shape.afterOutput.empty())
            eval.push_back("        p_output_effects();");
    }
    if (shape.activity.eventTwoLayer && options.dynamicCounts)
        eval.push_back("        observeDynamicCounts();");
    eval.emplace_back("        runtime_.endEval();");
    if (!shape.activity.eventTwoLayer && options.dynamicCounts)
        eval.emplace_back("        observeDynamicCounts();");
    if (model.backdoor) eval.emplace_back("        grh_backdoor_ready_ = true;");
    if (trackTopActive)
        eval.push_back("        may_have_top_active_ = false;");
    eval.insert(eval.end(), {
        "        return;",
        "    }"
    });
    if (skipIdleResample) eval.emplace_back("    prev_again = again;");
    eval.insert(eval.end(), {
        "}",
        "throw std::runtime_error(\"GRH event schedule did not converge\");"
    });
    addFunction(model.functions, "void", "eval", "", std::move(eval), true);

    // Descriptor rows retain per-state provenance and share one initializer.
    auto dump = takeCode(shape.dumpState, model.provenanceGraph);
    if (model.waveform) {
        addFunction(model.functions, "void", "visitStates", "std::FILE* stream, grh_runtime::Waveform* wave",
                    std::move(dump), false, " const");
        dump = {"visitStates(stream, nullptr);"};
    }
    dump.insert(dump.begin(), "if (!stream) return;");
    addFunction(model.functions, "void", "dumpState", "std::FILE* stream", std::move(dump), true, " const", "stream");
    addFunction(model.functions, model.className + "::PerfCounters", "perf_counters", "",
                {shape.activity.perfCounters ? "return perf_;" : "return {};"}, true, " const");
    addFunction(model.functions, "void", "set_runtime_profile_enabled", "bool enabled",
                {"if (enabled) throw std::logic_error(\"GRH runtime profiling is unsupported\");"}, true, "", "enabled");
    addFunction(model.functions, "void", "dump_runtime_profile", "", {}, true, " const");
    addFunction(model.functions, "void", "configure_waveform", "bool enabled",
                {"configure_waveform(enabled, nullptr);"}, true, "", "enabled");
    if (model.waveform) {
        model.privateMembers.push_back("std::unique_ptr<grh_runtime::Waveform> grh_waveform_{};");
        Code open{"grh_waveform_.reset();", "if (!enabled) return;",
                  "auto wave = std::make_unique<grh_runtime::Waveform>(path, \"" +
                      model.fileStem.substr(filePrefix.size()) + "\");"};
        for (auto& line : shape.waveformPorts) open.emplace_back(std::move(line));
        open.emplace_back("visitStates(nullptr, wave.get());");
        open.emplace_back("grh_waveform_ = std::move(wave);");
        addFunction(model.functions, "void", "configure_waveform", "bool enabled, const char* path",
                    std::move(open), true, "", "enabled, path");
        addFunction(model.functions, "bool", "waveform_enabled", "",
                    {"return bool(grh_waveform_);"}, true, " const");
        addFunction(model.functions, "void", "dump_waveform", "std::uint64_t time",
                    {"if (grh_waveform_) grh_waveform_->dump(time);"}, true, "", "time");
        return;
    }
    addFunction(model.functions, "void", "configure_waveform", "bool enabled, const char* path",
                {"if (enabled) throw std::logic_error(\"GRH waveform capture is unsupported\");"}, true, "", "enabled, path");
    addFunction(model.functions, "bool", "waveform_enabled", "", {"return false;"}, true, " const");
}

namespace {

void resolveSampleTags(std::string& code, bool sampled, bool parallel = false)
{
    using shape_detail::sampleBegin;
    using shape_detail::sampleEnd;
    std::size_t offset = 0;
    while ((offset = code.find(sampleBegin, offset)) != std::string::npos) {
        const auto end = code.find(sampleEnd, offset + sampleBegin.size());
        if (end == std::string::npos)
            throw std::logic_error("Unclosed generated GRHSIM sample fragment");
        if (sampled) {
            code.replace(end, sampleEnd.size(), parallel ? "}" : "");
            code.replace(offset, sampleBegin.size(), parallel ? "{ std::lock_guard lock(sample_mutex_); " : "");
            continue;
        }
        const auto newlines = std::count(code.begin() + offset, code.begin() + end, '\n');
        code.replace(offset, end + sampleEnd.size() - offset, newlines, '\n');
        offset += newlines;
    }
}

void visitModelCalls(std::string_view code, const auto& visit)
{
    const auto identifier = [](unsigned char c) { return std::isalnum(c) || c == '_'; };
    for (std::size_t offset = 0; offset < code.size();) {
        const auto first = offset++;
        const auto ch = code[first];
        if (ch == '"' || ch == '\'') {
            while (offset < code.size()) {
                if (code[offset] == ch) {
                    ++offset;
                    break;
                }
                if (code[offset++] == '\\' && offset < code.size()) ++offset;
            }
            continue;
        }
        if (!identifier(static_cast<unsigned char>(ch))) continue;
        while (offset < code.size() && identifier(static_cast<unsigned char>(code[offset]))) ++offset;
        if (offset < code.size() && code[offset] == '(' &&
            (first == 0 || (code[first - 1] != ':' && code[first - 1] != '.')))
            visit(first, code.substr(first, offset - first));
    }
}

} // namespace

// Archive extraction follows unresolved references. Keep dispatchers ahead of
// their leaves and place each shared variant next to its first calling batch.
std::size_t orderByteFunctions(Skeleton& model)
{
    auto& functions = model.functions;
    std::unordered_map<std::string_view, std::size_t> names;
    for (std::size_t i = 0; i < functions.size(); ++i) names.emplace(functions[i].name, i);
    std::vector<std::size_t> order;
    std::vector<bool> seen(functions.size());
    const auto add = [&](std::size_t i) {
        if (seen[i]) return false;
        seen[i] = true;
        order.push_back(i);
        return true;
    };
    const auto tree = [&](auto& self, std::string_view name, std::string_view prefix) -> void {
        const auto it = names.find(name);
        if (it == names.end() || !add(it->second) || prefix.empty()) return;
        for (const auto& statement : functions[it->second].statements) {
            if (prefix != "p_nba" && statement.code.find(prefix) == std::string::npos) continue;
            visitModelCalls(statement.code, [&](std::size_t, std::string_view child) {
                if (child.starts_with(prefix) || (prefix == "p_nba" && child.starts_with("nba_state_")))
                    self(self, child, prefix);
            });
        }
    };
    const auto phase = [&](std::string_view name) { tree(tree, name, name); };
    for (const auto name : {"eval", "sampled_eval"}) tree(tree, name, {});
    phase("p_input");
    phase("p_event");
    for (const auto name : {"p_compute", "p_compute_top"}) tree(tree, name, {});
    tree(tree, "p_compute_event", "p_compute_event_");
    for (const auto& function : functions)
        if (function.name.starts_with("p_compute_batch_"))
            tree(tree, function.name, "compute_shared_");
    std::unordered_map<std::string_view, std::size_t> lastHelper;
    for (auto i = order.size(); i-- > 0;) {
        auto& function = functions[order[i]];
        if (!function.name.starts_with("compute_shared_")) continue;
        const auto group = std::string_view(function.name).substr(function.name.rfind('_') + 1);
        const auto [it, inserted] = lastHelper.emplace(group, order[i]);
        if (!inserted && !function.tableDefinition.empty())
            functions[it->second].tableDefinition = std::move(function.tableDefinition);
    }
    phase("p_nba");
    phase("p_output");
    phase("p_output_effects");
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const auto& name = functions[i].name;
        if (name.starts_with("activate") || name == "countActive") add(i);
    }
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const auto& name = functions[i].name;
        if (name.starts_with("value_readers_") || name.starts_with("backward_value_readers_") ||
            name == "top_activity_mask" || name == "state_activity_entry") add(i);
    }
    const auto coldBegin = order.size();
    std::vector<std::size_t> callers(functions.size());
    for (const auto& function : functions) {
        for (const auto& statement : function.statements) {
            if (statement.code.find("compute_node_") == std::string::npos) continue;
            visitModelCalls(statement.code, [&](std::size_t, std::string_view child) {
                if (child.starts_with("compute_node_") && names.contains(child)) ++callers[names.at(child)];
            });
        }
    }
    for (const bool shared : {true, false}) {
        for (std::size_t i = 0; i < functions.size(); ++i) {
            const auto& name = functions[i].name;
            if ((callers[i] >= 2) == shared && name.starts_with("compute_node_") &&
                name.find("_segment") == std::string::npos)
                tree(tree, name, "compute_node_");
        }
    }
    for (const auto name : {"init", "initialize_storage", "dumpState"}) phase(name);
    for (std::size_t i = 0; i < functions.size(); ++i) add(i);
    std::vector<ModelFunction> ordered;
    ordered.reserve(order.size());
    for (auto i : order) ordered.push_back(std::move(functions[i]));
    functions = std::move(ordered);
    return coldBegin;
}

void addSampling(Skeleton& model, Shape& shape, const SkeletonOptions& options)
{
    if (!model.sampleState) return;
    auto& functions = model.functions;
    auto& sampling = *shape.sampling;
    const auto capture = [&](const std::string& name, std::vector<Statement>& statements) {
        for (auto& statement : statements) resolveSampleTags(statement.code, true);
        addPhase(functions, name, statements, options.maxFunctionOps, model.provenanceGraph);
    };

    const auto originalCount = functions.size();
    std::unordered_map<std::string_view, std::size_t> names;
    for (std::size_t i = 0; i < originalCount; ++i)
        names.emplace(functions[i].name, i);
    const auto eval = names.at("eval");
    std::vector<std::vector<std::size_t>> callers(originalCount);
    std::vector<bool> sampled(originalCount);
    std::vector<std::size_t> work;
    const auto require = [&](std::size_t function) {
        if (sampled[function]) return;
        sampled[function] = true;
        work.push_back(function);
    };
    require(eval);
    for (std::size_t i = 0; i < originalCount; ++i) {
        for (const auto& statement : functions[i].statements) {
            if (statement.code.find(shape_detail::sampleBegin) != std::string::npos) require(i);
            visitModelCalls(statement.code, [&](std::size_t, std::string_view name) {
                const auto found = names.find(name);
                if (found != names.end()) callers[found->second].push_back(i);
            });
        }
    }
    for (std::size_t i = 0; i < work.size(); ++i)
        for (const auto caller : callers[work[i]]) require(caller);

    // Keep the original call tree free of sampler calls and branches.
    std::vector<ModelFunction> variants;
    for (std::size_t i = 0; i < originalCount; ++i) {
        if (!sampled[i]) continue;
        auto variant = functions[i];
        variant.name.insert(0, "sampled_");
        variant.isPublic = false;
        for (auto& statement : variant.statements) {
            resolveSampleTags(statement.code, true, model.simThreads > 1);
            std::vector<std::size_t> replacements;
            visitModelCalls(statement.code, [&](std::size_t offset, std::string_view name) {
                const auto found = names.find(name);
                if (found != names.end() && sampled[found->second]) replacements.push_back(offset);
            });
            for (auto offset = replacements.rbegin(); offset != replacements.rend(); ++offset)
                statement.code.insert(*offset, "sampled_");
        }
        if (i == eval) {
            auto& body = variant.statements;
            body.insert(body.begin(), "if (grh_sample_.first()) p_sample_baseline();");
            body.insert(std::ranges::find(body, "        runtime_.endEval();", &ModelStatement::code),
                        {"        p_sample_final();", "        grh_sample_.end();"});
        }
        variants.push_back(std::move(variant));
        for (auto& statement : functions[i].statements) resolveSampleTags(statement.code, false);
    }
    functions[eval].statements.insert(functions[eval].statements.begin(),
                                      "if (grh_sample_.begin()) return sampled_eval();");
    appendFunctions(functions, std::move(variants));
    capture("p_sample_baseline", sampling.baselines);
    capture("p_sample_final", sampling.finalStates);
}

} // namespace skeleton_detail

std::string ActivityPlan::countPerf(std::string_view field) const
{
    const auto counter = "perf_." + std::string(field);
    return parallel ? "std::atomic_ref(" + counter + ").fetch_add(1, std::memory_order_relaxed);" :
                      "++" + counter + ";";
}

std::string ActivityPlan::rearm(std::size_t slot) const
{
    const auto dst = "active_[" + std::to_string(slot / 8) + "]";
    const auto bit = std::to_string(1U << (slot % 8)) + "U";
    return "Sync::orByte(" + dst + ", " + bit + ");\n";
}

std::string ActivityPlan::requestFlag(std::string field, std::string condition) const
{
    return condition.empty() ? "Sync::setFlag(" + field + ");\n" :
                               "Sync::orFlag(" + field + ", " + condition + ");\n";
}

std::string ActivityPlan::dirtyEventValue(core::ValueId value, std::string_view maskExpr) const
{
    if (const auto it = eventValueBlocks.find(value); it != eventValueBlocks.end())
        return dirtyBlocks("event_dirty_", it->second, maskExpr);
    return {};
}

std::string ActivityPlan::dirtyAllEvents() const
{
    std::string code;
    const auto mark = [&](std::size_t word, std::size_t count) {
        while (count) {
            const auto bits = std::min(activityWordBits, count);
            const auto mask = UINT64_MAX >> (activityWordBits - bits);
            code += "Sync::orDirty(event_dirty_[" + std::to_string(word++) + "], " + wordMask(mask) + ");\n";
            count -= bits;
        }
    };
    if (eventLanes.empty()) mark(0, eventBlockCount);
    else for (auto lane : eventLanes) mark(lane.firstWord, lane.count);
    return code;
}

bool ActivityPlan::hasOutputDirty(core::ValueId value) const
{
    return outputValueBlocks.contains(value) || outputPortBlocks.contains(value);
}

std::string ActivityPlan::dirtyOutputValue(core::ValueId value, bool inOutput, std::string_view maskExpr) const
{
    std::string result;
    if (const auto it = outputValueBlocks.find(value); it != outputValueBlocks.end())
        result += dirtyBlocks("output_dirty_", it->second, maskExpr);
    if (const auto it = outputPortBlocks.find(value); it != outputPortBlocks.end())
        result += dirtyBlocks("output_port_dirty_", it->second, maskExpr);
    // Output's forward publications are consumed in this same pass.
    if (!inOutput && !result.empty())
        result.insert(0, requestFlag("need_output_", maskExpr.empty() ? "" : "(" + std::string(maskExpr) + " != 0)"));
    return result;
}

std::string ActivityPlan::markActive(std::string_view word, std::string_view mask) const
{
    if (dynamicCounts) return "countActive(" + std::string(word) + ", " + std::string(mask) + ");";
    if (indexedWords() || gsimByteDispatch)
        return "activateWord(" + std::string(word) + ", " + std::string(mask) + ");";
    return "active_[" + std::string(word) + "] |= " + std::string(mask) + ";";
}

std::string ActivityPlan::bytePublicationArguments(std::size_t publisherSlot) const
{
    if (!gsimByteDispatch) return {};
    if (!dynamicCounts) return publisherSlot == partition::noNode ? ", ~std::size_t{0}" :
                              ", " + std::to_string(publisherSlot / activityWordBits);
    if (publisherSlot == partition::noNode) return ", 0, nullptr, 0";
    return ", " + std::to_string(publisherSlot) + ", &pendingByte, eligibleByte";
}

namespace {

// The current byte was just cleared. Never reload the containing 64-bit
// word here. Only eligible later slots can join the live snapshot.
enum class ByteSource { Word, Constant, Change, Accumulator };

unsigned nonzeroBytes(std::uint64_t mask)
{
    unsigned count = 0;
    for (; mask; mask >>= 8) count += (mask & 255) != 0;
    return count;
}

std::string byteBits(std::uint8_t bits, std::string_view change)
{
    if (change.empty()) return std::to_string(bits) + "U";
    if (bits == 1) return std::string(change);
    if (std::has_single_bit(bits))
        return "static_cast<std::uint8_t>(" + std::string(change) + " << " + std::to_string(std::countr_zero(bits)) + ")";
    return "static_cast<std::uint8_t>(-" + std::string(change) + ") & " + std::to_string(bits) + "U";
}

std::string publishBytes(const ActivityPlan& activity, ActivityPlan::WordMask target, std::string_view mask, std::size_t publisherSlot,
                         ByteSource source = ByteSource::Word)
{
    std::string code;
    for (auto remaining = target.mask; remaining;) {
        const auto shift = std::countr_zero(remaining) & ~7;
        remaining &= ~(std::uint64_t{255} << shift);
        const auto byte = target.word * 8 + shift / 8;
        const auto bits = static_cast<std::uint8_t>(target.mask >> shift);
        const auto backward = static_cast<std::uint8_t>(target.backward >> shift);
        auto later = byte == publisherSlot / 8 ?
            static_cast<std::uint8_t>(0xffU << (publisherSlot % 8 + 1)) : 0;
        if (later && activity.parallel && publisherSlot != partition::noNode)
            later &= (1U << std::min<std::size_t>(8, activity.taskEnd[publisherSlot] - byte * 8)) - 1U;
        const auto active = "active_[" + std::to_string(byte) + "]";
        if (!code.empty()) code += "\n";
        std::string value;
        if (source == ByteSource::Word)
            value = "static_cast<std::uint8_t>((" + std::string(mask) + ") >> " + std::to_string(shift) + ")";
        else if (source == ByteSource::Accumulator)
            value = mask;
        else
            value = byteBits(bits, source == ByteSource::Change ? mask : std::string_view{});
        if (bits & later) {
            const auto local = "eligibleByte & " + std::to_string(later) + "U";
            code += "pendingByte |= " + value + " & " + local + ";\n";
            value += " & ~(" + local + ")";
        }
        const bool local = activity.parallel && publisherSlot != partition::noNode &&
                           (activity.orderedByte.at(byte) ||
                            (activity.taskEnd[byte * 8] == activity.taskEnd[publisherSlot] &&
                             (byte + 1) * 8 <= activity.taskEnd[publisherSlot]));
        const std::string sync = local ? "grh_runtime::Sync<false>" : "Sync";
        if (backward)
            code += "again |= " + sync + "::orBackwardByte(" + active + ", " + value + ", " +
                    std::to_string(backward) + "U);";
        else code += sync + "::orByte(" + active + ", " + value + ");";
    }
    return code;
}

} // namespace

std::string ActivityPlan::markComputeActive(WordMask target, std::string_view mask, std::size_t publisherSlot) const
{
    const auto [word, knownMask, backward] = target;
    const auto index = std::to_string(word);
    const auto publisherWord = publisherSlot == partition::noNode ? partition::noNode :
                               publisherSlot / activityWordBits;
    if (mask.empty()) {
        if (byteDispatch() && (parallel || word == publisherWord || nonzeroBytes(knownMask) == 1))
            return publishBytes(*this, target, {}, publisherSlot, ByteSource::Constant);
        return markComputeActive(target, wordMask(knownMask), publisherSlot);
    }
    if (byteDispatch() && (parallel || word == publisherWord))
        return publishBytes(*this, target, mask, publisherSlot);
    if (gsimByteDispatch && word == publisherWord && publisherSlot % 8 != 7) {
        const auto flag = backward ? "again |= " : "";
        return flag + std::string("activateComputeByte(") + index + ", " + std::string(mask) +
            ", " + wordMask(backward) + bytePublicationArguments(publisherSlot) + ");";
    }
    if (word == publisherWord && activityWordRegisters) {
        if (backward == 0) return "activeWord |= " + std::string(mask) + ";";
        return continuationFlag(*this) + " |= activateBackwardInWord(activeWord, " + std::string(mask) +
               ", " + wordMask(backward) + ");";
    }
    if (backward == 0) return markActive(index, mask);
    return continuationFlag(*this) + " |= activateBackward(" + index + ", " + std::string(mask) +
           ", " + wordMask(backward) + ");";
}

bool ActivityPlan::byteAccumulator(WordMask target) const
{
    return byteDispatch() && nonzeroBytes(target.mask) == 1;
}

std::string ActivityPlan::flushAccumulator(WordMask target, std::string_view name, std::size_t slot) const
{
    if (byteAccumulator(target)) return publishBytes(*this, target, name, slot, ByteSource::Accumulator);
    return markComputeActive(target, name, slot);
}

std::string ActivityPlan::publishWord(WordMask target, std::size_t slot, std::span<const WordMask> aggregates,
                                       std::string_view frame, std::string_view maskExpr,
                                       std::string_view changeBit) const
{
    const auto merged = std::ranges::find(aggregates, target.word, &WordMask::word);
    if (merged != aggregates.end() && byteAccumulator(*merged)) {
        const auto shift = std::countr_zero(merged->mask) & ~7;
        const auto bits = static_cast<std::uint8_t>(target.mask >> shift);
        const auto value = maskExpr.empty() || !changeBit.empty() ? byteBits(bits, changeBit) :
            std::string(maskExpr) + " & " + byteBits(bits, {});
        return accumulate(slot, target.word, value, frame);
    }
    if (merged == aggregates.end() && byteDispatch() && !changeBit.empty() &&
        (parallel || target.word == slot / activityWordBits || nonzeroBytes(target.mask) == 1))
        return publishBytes(*this, target, changeBit, slot, ByteSource::Change) + "\n";
    std::string bits;
    if (!maskExpr.empty()) bits = std::string(maskExpr) + " & " + std::to_string(target.mask) + "ULL";
    if (merged != aggregates.end()) {
        if (!bits.empty() && byteDispatch()) bits = "scalarActivityMask(" + bits + ")";
        return accumulate(slot, target.word, bits.empty() ? wordMask(target.mask) : bits, frame);
    }
    return markComputeActive(target, bits, slot) + "\n";
}

std::string ActivityPlan::markDecoderActive(std::span<const WordMask> words, std::size_t publisherSlot) const
{
    const bool backward = std::ranges::any_of(words, [](const auto& row) { return row.backward != 0; });
    if (dynamicCounts)
        return "again |= activateComputeByte(word.index, word.mask, " + std::string(backward ? "word.backward" : "0") +
               bytePublicationArguments(publisherSlot) + ");\n";
    WordMask local{publisherSlot / activityWordBits};
    bool external = false;
    for (const auto& row : words) {
        if (row.word == local.word) {
            local.mask |= row.mask;
            local.backward |= row.backward;
        } else external |= row.backward != 0;
    }
    const std::string other = external ? "again |= activateBackward(word.index, word.mask, word.backward);\n" :
                                         "activateWord(word.index, word.mask);\n";
    if (!local.mask) return other;
    return "if (word.index == " + std::to_string(local.word) + ") {\n" +
           publishBytes(*this, local, "word.mask", publisherSlot) + "\n} else {\n" + other + "}\n";
}

std::string ActivityPlan::accumulate(std::size_t publisher, std::size_t word, std::string_view mask,
                                    std::string_view frame) const
{
    const auto target = std::string(frame) + "grh_active_mask_" + std::to_string(publisher) +
        "_" + std::to_string(word);
    std::string result;
    if (eventTwoLayer && dynamicCounts)
        result = "grh_count_attempts_ += __builtin_popcountll(" + target + " & (" + std::string(mask) + "));\n";
    return result + target + " |= " + std::string(mask) + ";\n";
}

std::string ActivityPlan::changeName(std::size_t slot, std::size_t group)
{
    return "grh_chg_" + std::to_string(slot) + "_" + std::to_string(group);
}

std::string ActivityPlan::flushChange(const NodePublications& plan, std::size_t slot, std::size_t group,
                                      std::string_view frame) const
{
    const auto& target = plan.groups[group].target;
    const auto flag = std::string(frame) + changeName(slot, group);
    const auto aggregates = target.readsProducer ? std::span<const WordMask>{} : std::span(plan.words);
    const auto calls = std::ranges::count_if(target.words, [&](const WordMask& word) {
        return word.word != slot / activityWordBits && !byteAccumulator(word) &&
               !std::ranges::binary_search(aggregates, word.word, {}, &WordMask::word);
    });
    const auto rows = [](const Blocks& blocks) {
        std::size_t count = 0, last = partition::noNode;
        for (const auto block : blocks) {
            const auto word = block / activityWordBits;
            count += word != last;
            last = word;
        }
        return count;
    };
    const bool masked = !plan.groups[group].allCommits && calls <= 2 &&
        rows(target.eventBlocks) + rows(target.outputBlocks) + rows(target.portBlocks) <= 2;
    const std::string_view mask = masked ? "grh_cm" : "";
    const auto request = masked ? "(" + flag + " != 0)" : "";
    std::string result;
    if (target.eventResample) result += requestFlag("need_event_", request);
    if (target.state || target.eventResample) result += dirtyBlocks("event_dirty_", target.eventBlocks, mask);
    if (target.notifyOutput) {
        result += requestFlag("need_output_", request);
        result += dirtyBlocks("output_dirty_", target.outputBlocks, mask);
        result += dirtyBlocks("output_port_dirty_", target.portBlocks, mask);
    }
    for (const auto& word : target.words)
        result += publishWord(word, slot, aggregates, frame, mask, masked ? std::string_view(flag) : "");
    if (!masked) return "if (" + flag + ") {\n" + result + "}\n";
    if (result.find(mask) == std::string::npos) return result;
    return "{\nconst auto grh_cm = -static_cast<std::uint64_t>(" + flag + ");\n" + result + "}\n";
}

std::string ActivityPlan::valueChanged(std::size_t boundary) const
{
    const auto& target = values.at(boundary);
    if (target.fallback != partition::noNode) return valueTableChanged(target.fallback);
    std::string result;
    for (const auto& word : target.words)
        result += markComputeActive({word.word, word.mask, 0}, {}, partition::noNode) + "\n";
    return result;
}

std::string ActivityPlan::valueTableChanged(std::size_t row, std::size_t publisherSlot) const
{
    const auto& table = valueFallbacks.at(row);
    std::string result;
    auto local = table.words.size();
    if (byteDispatch() && publisherSlot != partition::noNode) {
        const auto word = publisherSlot / activityWordBits;
        const auto it = std::ranges::lower_bound(table.words, word, {}, &WordMask::word);
        if (it != table.words.end() && it->word == word) {
            result = publishBytes(*this, *it, {}, publisherSlot, ByteSource::Constant) + "\n";
            local = static_cast<std::size_t>(it - table.words.begin());
        }
    }
    if (byteDispatch() && !table.backward) {
        // A shared row may have different publishers. Split at the one word
        // handled above for this caller only, keeping the stored row intact.
        const auto append = [&](std::size_t first, std::size_t last) {
            if (first < last)
                result += "activateValue(" + std::to_string(row) + ", " + std::to_string(first) +
                          ", " + std::to_string(last) + ");\n";
        };
        append(0, local);
        if (local < table.words.size()) append(local + 1, table.words.size());
        return result;
    }
    const auto arguments = bytePublicationArguments(publisherSlot);
    if (table.backward)
        return result + continuationFlag(*this) + " |= activateBackwardValue(" + std::to_string(row) + arguments + ");\n";
    return result + "activateValue(" + std::to_string(row) + ", ~std::uint64_t{0}" + arguments + ");\n";
}

std::span<const ActivityPlan::WordMask> ActivityPlan::valueMasks(std::size_t boundary) const
{
    const auto& row = values.at(boundary);
    if (row.fallback != partition::noNode)
        return valueFallbacks.at(row.fallback).words;
    return row.words;
}

std::span<const ActivityPlan::StateWordMask> ActivityPlan::stateMasks(std::size_t state, core::OperationId write) const
{
    if (write) {
        if (const auto it = leafReaders.find(write); it != leafReaders.end())
            return it->second;
    }
    const auto& row = states.at(state);
    return std::span(stateWords).subspan(row.begin, row.count);
}

std::string ActivityPlan::stateChanged(std::size_t state, std::size_t writerSlot,
                                       std::span<const WordMask> aggregatedWords, std::string_view frame,
                                       core::OperationId write, std::string_view maskExpr,
                                       std::string_view changeBit) const
{
    const auto& row = states.at(state);
    const auto writerWord = writerSlot == partition::noNode ? partition::noNode : writerSlot / activityWordBits;
    const auto masks = stateMasks(state, write);
    std::string result;
    if (eventTwoLayer) {
        const auto request = maskExpr.empty() ? "" : "(" + std::string(maskExpr) + " != 0)";
        if (row.eventResample) result = requestFlag("need_event_", request);
        if (const auto it = eventStateBlocks.find(state); it != eventStateBlocks.end())
            result += dirtyBlocks("event_dirty_", it->second, maskExpr);
        if (const auto it = outputStateBlocks.find(state); it != outputStateBlocks.end())
            result += requestFlag("need_output_", request) + dirtyBlocks("output_dirty_", it->second, maskExpr);
    } else if (preciseRoundContinuation && (writerSlot == partition::noNode || row.eventResample || observableEventPulses))
        result = "changed = true;\n";
    if (row.tableBegin != partition::noNode && !leafReaders.contains(write)) {
        if (gsimByteDispatch && !dynamicCounts && writerSlot != partition::noNode) {
            const auto it = std::ranges::lower_bound(masks, writerWord, {}, &StateWordMask::word);
            if (it != masks.end() && it->word == writerWord) {
                const auto local = stateMask(*it, writerSlot);
                result += publishBytes(*this, local, {}, writerSlot, ByteSource::Constant) + "\n";
            }
        }
        const auto change = plan::planStateTableChange(*this, state, writerSlot);
        const auto begin = std::to_string(row.tableBegin);
        const auto end = std::to_string(row.tableBegin + row.count * 2);
        const auto slot = writerWord == partition::noNode ? "~std::size_t{0}" : std::to_string(writerWord);
        const auto arguments = bytePublicationArguments(writerSlot);
        if (change.backwardEnd) {
            return result + continuationFlag(*this) + " |= activateBackwardState(" + begin + ", " + end + ", " +
                   std::to_string(*change.backwardEnd) + ", " + slot + ", " + wordMask(change.backwardMask) +
                   ", " + wordMask(change.keepMask) + arguments + ");\n";
        }
        return result + "activateState(" + begin + ", " + end + ", " + slot +
                        ", " + wordMask(change.keepMask) + arguments + ");\n";
    }
    for (const auto& stateWord : masks) {
        const auto word = stateMask(stateWord, writerSlot);
        if (!word.mask) continue;
        result += publishWord({word.word, word.mask, preciseRoundContinuation ? word.backward : 0},
                              writerSlot, aggregatedWords, frame, maskExpr, changeBit);
    }
    return result;
}

namespace skeleton_detail {
namespace {

void countPublication(PublicationStats& stats, std::size_t forward, std::size_t backward,
                      bool resample)
{
    stats.forwardSites += forward != 0;
    stats.backwardSites += backward != 0;
    stats.forwardTargets += forward;
    stats.backwardTargets += backward;
    stats.eventResampleSites += resample;
}

} // namespace

PublicationStats countPublications(const core::Graph& graph, const partition::Schedule& schedule,
                                   const ActivityPlan& activity)
{
    PublicationStats stats;
    const auto scannedTargets = [](const ActivityPlan::WordMask& word, std::size_t publisher) {
        if (publisher == partition::noNode || word.word < publisher / activityWordBits) return word.mask;
        if (word.word > publisher / activityWordBits) return std::uint64_t{0};
        return word.mask & (UINT64_MAX >> (activityWordBits - 1 - publisher % activityWordBits));
    };
    for (std::size_t i = 0; i < schedule.boundaries.size(); ++i) {
        const auto producer = schedule.boundaries[i].producer;
        if (producer == partition::noNode) continue;
        std::size_t forward = 0, backward = 0;
        bool scanned = false;
        for (const auto& word : activity.valueMasks(i)) {
            const auto earlier = activity.eventTwoLayer ? scannedTargets(word, activity.slots[producer]) :
                                                          word.backward;
            forward += std::popcount(word.mask & ~earlier);
            backward += std::popcount(earlier);
            scanned |= word.backward != 0;
        }
        countPublication(stats, forward, backward, activity.values[i].eventResample);
        if (activity.eventTwoLayer) {
            stats.againBoundaryCandidates += backward != 0;
            stats.againBoundarySites += scanned;
        }
    }
    std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash> stateIndexes;
    stateIndexes.reserve(schedule.states.size());
    for (std::size_t i = 0; i < schedule.states.size(); ++i)
        stateIndexes.emplace(schedule.states[i].declaration, i);
    for (const auto node : schedule.compute) {
        for (const auto op : schedule.nodes[node].members) {
            const auto kind = graph.opKind(op);
            if (partition::isWrite(kind)) {
                const auto state = stateIndexes.at(partition::stateDeclaration(graph, op));
                const auto writer = activity.slots[node];
                std::size_t forward = 0, backward = 0;
                bool scanned = false;
                for (const auto& raw : activity.stateMasks(state, op)) {
                    const auto word = activity.stateMask(raw, writer);
                    const auto earlier = activity.eventTwoLayer ? scannedTargets(word, writer) : word.backward;
                    forward += std::popcount(word.mask & ~earlier);
                    backward += std::popcount(earlier);
                    scanned |= word.backward != 0;
                }
                countPublication(stats, forward, backward, activity.states[state].eventResample);
                stats.backwardStateSites += backward != 0;
                if (activity.eventTwoLayer) {
                    stats.againStateCandidates += backward != 0;
                    stats.againStateSites += scanned;
                }
            } else if (activity.eventTwoLayer ? partition::isEdgeDrivenCall(graph, op) :
                       partition::isCall(kind) && !schedule.nodes[node].gate.empty() &&
                           (kind != dialect::grhsim::op::systemTask ||
                            core::readAttribute<std::string>(graph, op, "procKind") != "initial")) {
                countPublication(stats, 0, 1, false);
                ++stats.reactivateSites;
            }
        }
    }
    if (activity.eventTwoLayer) {
        for (std::size_t state = 0; state < schedule.states.size(); ++state) {
            const auto writes = schedule.states[state].nba.size();
            if (writes == 0) continue;
            const auto masks = activity.stateMasks(state);
            if (std::ranges::any_of(masks, [](const auto& word) { return (word.readers | word.writers) != 0; }))
                stats.againStateCandidates += writes;
            if (std::ranges::any_of(masks, [&](const auto& word) {
                    return activity.stateMask(word, partition::noNode).backward != 0;
                }))
                stats.againStateSites += writes;
        }
    }
    return stats;
}

Skeleton makeSkeleton(const core::Graph& graph, const partition::Schedule& schedule, Shape& shape,
                      const partition::SkeletonOptions& options, std::size_t threads)
{
    Skeleton model;
    if (core::detail::firrtlProvenanceEnabled()) {
        model.provenanceGraph = &graph;
        model.nodeProvenance = collectNodeProvenance(graph, schedule, threads);
        model.computeProvenanceSlots = schedule.compute;
    }
    model.className = std::move(shape.className);
    model.fileStem = std::move(shape.fileStem);
    model.publicMembers = std::move(shape.publicMembers);
    model.privateMembers = std::move(shape.members);
    const auto* snapshot = std::getenv("WOLVRIX_GRHSIM_SNAPSHOT");
    model.snapshot = snapshot && std::string_view(snapshot) == "1";
    if (model.snapshot) {
        // Shape contains only individual value-initialized fields. Capture these
        // before adding references, runtime resources, helper code or tables.
        const auto fieldName = [](const std::string& declaration) {
            const auto space = declaration.rfind(' ');
            if (space == std::string::npos || !declaration.ends_with("{};") || space + 4 >= declaration.size())
                throw std::logic_error("Unexpected GRHSIM snapshot field: " + declaration);
            return declaration.substr(space + 1, declaration.size() - space - 4);
        };
        for (const auto& field : model.publicMembers)
            model.snapshotFields.push_back("model_." + fieldName(field));
        for (const auto& field : model.privateMembers)
            model.snapshotFields.push_back(fieldName(field));
        if (shape.activity.perfCounters) model.snapshotFields.push_back("perf_");
        if (options.dynamicCounts) {
            for (const auto name : {"exec", "changed", "attempts", "transitions", "scanned_words",
                                    "nonempty_words", "eligible_words", "event_blocks", "event_total"})
                model.snapshotFields.push_back(std::string("grh_count_") + name + "_");
        }
        if (shape.sampling)
            throw std::invalid_argument("GRHSIM snapshot cannot be combined with state sampling");
    }
    model.privateMembers.insert(model.privateMembers.begin(), model.className + "& model_;");
    model.declarations = std::move(shape.declarations);
    model.maxNativeWidth = shape.maxNativeWidth;
    model.dynamicCounts = options.dynamicCounts;
    model.eventTwoLayer = shape.activity.eventTwoLayer;
    model.simThreads = schedule.simThreads;
    model.sampleState = shape.sampling.has_value();
    model.backdoor = std::move(shape.backdoor);
    if (model.backdoor) {
        const auto& states = model.backdoor->states;
        for (std::size_t i = 0; i < states.size(); ++i) {
            if (i % BackdoorPlan::statesPerShard == 0) {
                const auto name = model.fileStem + "_backdoor_" + std::to_string(i / BackdoorPlan::statesPerShard);
                model.tables.push_back({name, {}, true});
                model.tables.back().entries.reserve(3 * std::min(BackdoorPlan::statesPerShard, states.size() - i));
            }
            const auto& state = states[i];
            // Pool type supplies the kind and extent. Narrow pools can mix declared widths.
            model.tables.back().entries.insert(model.tables.back().entries.end(),
                {state.pool, state.slot, static_cast<std::size_t>(state.type.leafWidth())});
        }
    }
    model.waveform = shape.waveform;
    if (model.sampleState) model.sampleObjects = std::move(shape.sampling->objects);
    model.activityDrivenOutputs = schedule.cones.activityDrivenOutputs;
    model.publications = shape.activity.publications;
    model.preciseRoundContinuation = shape.activity.preciseRoundContinuation;

    return model;
}

} // namespace skeleton_detail
} // namespace wolvrix::lib::transform::emit
