#include "core/generation_options.hpp"
#include "transform/grhsim-emit/skeleton.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/commit-plan.hpp"
#include "transform/grhsim-partition/war-policy.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/grhsim-progsynth/histogram.hpp"
#include "../grhsim-partition/skeleton-decisions.hpp"
#include "../grhsim-simplify/local-rules.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "shape-internal.hpp"
#include "shared-rows.hpp"
#include "state-transfer.hpp"

namespace wolvrix::lib::transform::emit {
namespace {

using Code = std::vector<ModelStatement>;
using Origin = std::shared_ptr<const CppOrigin>;
using partition::CommitPlacementMode;
using partition::SkeletonOptions;
using partition::resolveCommitPlacementMode;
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
    code.emplace_back("}, this, mt_pool_.ccdMaskForThreads(" + std::to_string(threads) + "));");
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

bool addPhysicalMasks(Skeleton& model, const ActivityPlan& activity, const std::string& name,
                      const plan::ActivityTable& table, bool state)
{
    using Lookup = plan::ActivityTable::Lookup;
    if (model.cacheGroups <= 1 || !activity.byteDispatch() || activity.taskBytes.empty() ||
        table.lookup != Lookup::Direct || sizeof(std::size_t) < 8)
        return false;
    std::vector<std::size_t> offsets{0}, targets;
    for (std::size_t index = 0; index < table.entries.size(); index += 2) {
        const auto word = table.entries[index];
        auto mask = table.entries[index + 1];
        if (activity.hotPlan && !state) mask = activity.effectiveWordMask({word, mask, 0}).mask;
        while (mask) {
            const auto shift = std::countr_zero(mask) & ~7;
            const auto bits = static_cast<std::uint8_t>(mask >> shift);
            const auto logical = word * 8 + shift / 8;
            if (logical > UINT32_MAX) return false;
            auto byte = logical;
            do {
                const auto& part = activity.taskBytes.at(byte);
                if (const auto selected = bits & part.mask) {
                    if (part.offset > (UINT32_MAX >> 8) || targets.size() >= table.shardSize) return false;
                    const auto target = (part.offset << 8) | selected;
                    targets.push_back(state ? (std::uint64_t{logical} << 32) | target : target);
                }
                byte = part.next;
            } while (byte);
            mask &= ~(std::uint64_t{255} << shift);
        }
        offsets.push_back(targets.size());
    }
    if (targets.empty()) return false;
    addTable(model, name + "_start", {std::move(offsets), table.shardSize, Lookup::Direct});
    addTable(model, name + "_target", {std::move(targets), table.shardSize, Lookup::Direct});
    return true;
}

std::string activityStorage(const ActivityPlan& activity, std::size_t bytes)
{
    if (activity.taskBytes.empty())
        return "alignas(64) std::array<std::uint8_t, " + std::to_string(bytes) + "> active_{};";

    // Direct publications and task scans already name the owning part.
    // Only table-driven masks need to follow the chain of physical bytes.
    std::string offsets, links;
    std::size_t size = 0;
    for (std::size_t b = 0; b < activity.taskBytes.size(); ++b) {
        const auto& part = activity.taskBytes[b];
        size = std::max(size, part.offset + 1);
        if (b % 16 == 0) offsets += "\n        ";
        if (b % 16 == 0) links += "\n        ";
        const auto liveMask = (activity.hotPlan && b < activity.hotPlan->bytes.size())
            ? static_cast<unsigned>(part.mask & activity.hotPlan->bytes[b].liveActivity)
            : part.mask;
        offsets += std::to_string(part.offset) + ",";
        links += std::to_string((std::uint64_t(part.next) << 8) | liveMask) + ",";
    }
    const std::string indexType = size <= UINT16_MAX ? "std::uint16_t" : size <= UINT32_MAX ? "std::uint32_t" : "std::size_t";
    const std::string linkType = activity.taskBytes.size() <= (UINT32_MAX >> 8) ? "std::uint32_t" : "std::uint64_t";
    return "struct alignas(64) ActivityBytes {\n"
           "    static constexpr " + indexType + " offsets[] = {" + offsets + "\n    };\n"
           "    static constexpr " + linkType + " parts[] = {" + links + "\n    };\n"
           "    std::array<std::uint8_t, " + std::to_string(size) + "> bytes{};\n"
           "    std::uint8_t& operator[](std::size_t b) { return bytes[offsets[b]]; }\n"
           "    const std::uint8_t& operator[](std::size_t b) const { return bytes[offsets[b]]; }\n"
           R"CPP(    void fill(std::uint8_t value) {
        for (std::size_t b = 0; b < std::size(parts); ++b)
            bytes[offsets[b]] = static_cast<std::uint8_t>(value & parts[b]);
    }
    template<bool Track>
    std::uint8_t merge(std::size_t b, std::uint8_t bits) {
        std::uint8_t added = 0;
        do {
            const auto part = parts[b];
            const auto selected = static_cast<std::uint8_t>(bits & part);
            if (selected) {
                const auto old = Sync::orByte(bytes[offsets[b]], selected);
                if constexpr (Track) added |= selected & ~old;
            }
            b = part >> 8;
        } while (b);
        return added;
    }
} active_{};)CPP";
}

void addByteActivity(Skeleton& model, const ActivityPlan& activity)
{
    // Pad the final group for wide notification writes, as in the GSIM path.
    const auto bytes = ((activity.slots.size() + activityWordBits - 1) / activityWordBits) * 8;
    model.privateMembers.insert(model.privateMembers.begin(), activityStorage(activity, bytes));
    model.privateMembers.emplace_back(activity.taskBytes.empty() ?
        "template<bool Track> std::uint8_t mergeByte(std::size_t b, std::uint8_t bits) {\n"
        "    const auto old = Sync::orByte(active_[b], bits);\n"
        "    return Track ? bits & ~old : 0;\n}" :
        "template<bool Track> std::uint8_t mergeByte(std::size_t b, std::uint8_t bits) {\n"
        "    return active_.merge<Track>(b, bits);\n}");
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
    // Every byte of the span, including either partial end, has one owner.
    Word word;
    std::memcpy(&word, p, sizeof(word));
    return word;
}
template <std::size_t Bytes>
std::uint64_t takeByteActivity(std::size_t first, bool rearm = false) {
    static_assert(Bytes >= 1 && Bytes <= 8);
    auto* const bytes = &active_[first];
    std::uint64_t bits = 0;
    if constexpr (std::endian::native == std::endian::little) {
        std::memcpy(&bits, bytes, Bytes);
        if (bits && !rearm) std::memset(bytes, 0, Bytes);
    } else {
#pragma unroll
        for (std::size_t i = 0; i < Bytes; ++i) {
            const auto value = Sync::loadByte(bytes[i]);
            if (value && !rearm) Sync::clearByte(bytes[i], 255);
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
            added |= static_cast<std::uint64_t>(mergeByte<Track>(first + shift / 8, bits)) << shift;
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
        model.snapshotFields.push_back(activity.taskBytes.empty() ? "active_" : "active_.bytes");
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
    const bool directLocalOr = model.hierStateCut &&
        (model.hierIslands >= model.cacheGroups) &&
        core::generationFlag("w13-local-or-direct", true);
    model.privateMembers.emplace_back(
        (model.stateCut && !model.hierStateCut) ? "using Sync = grh_runtime::Sync<false>;" :
        directLocalOr ? "using Sync = grh_runtime::Sync<(SimThreads > 1), true>;" :
                        "using Sync = grh_runtime::Sync<(SimThreads > 1)>;");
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
        const auto* prefix = core::generationOption("counts-prefix");
        const auto stride = core::generationSize("counts-stride", 1);
        model.privateMembers.push_back("static grh_runtime::CountOptions default_counts() { return {" +
            shape_detail::quoteCpp(prefix ? prefix : "") + ", 0, " + std::to_string(stride) + "ULL}; }");
        model.privateMembers.push_back("grh_runtime::CountOptions grh_counts_;");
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
        ? "mergeByte<false>(node / 8, static_cast<std::uint8_t>(1U << (node % 8)));"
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
        addTable(model, "value_readers_offset", tables.values->offsets);
        const bool physical = addPhysicalMasks(model, activity, "value_readers", tables.values->entries, false);
        if (!physical) addTable(model, "value_readers_entry", tables.values->entries);
        if (physical) {
            addFunction(model.functions, "void", "activateValue",
                        "std::size_t value, std::size_t first, std::size_t last", {
                "const auto base = value_readers_offset(value) / 2;",
                "const auto end = value_readers_start(base + last);",
                "const auto start = value_readers_start(base + first);",
                "#if defined(__GNUC__) || defined(__clang__)",
                "if (end - start >= 16) {",
                "    for (auto index = start; index < end; ++index)",
                "        __builtin_prefetch(&active_.bytes[value_readers_target(index) >> 8], 1, 3);",
                "}",
                "#endif",
                "for (auto index = start; index < end; ++index) {",
                "    const auto target = value_readers_target(index);",
                "    Sync::orByte(active_.bytes[target >> 8], static_cast<std::uint8_t>(target));",
                "}"
            });
        } else if (localWord) {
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
        const bool physical = addPhysicalMasks(model, activity, "state_activity", *table, true);
        if (!physical || activity.preciseRoundContinuation) addTable(model, "state_activity_entry", *table);
        if (physical) addFunction(model.functions, "void", "activateState",
                    "std::size_t begin, std::size_t end, std::size_t writerWord, std::uint64_t keepMask" + byteParameters, {
            "const auto limit = state_activity_start(end / 2);",
            "const auto start = state_activity_start(begin / 2);",
            "#if defined(__GNUC__) || defined(__clang__)",
            "if (limit - start >= 16) {",
            "    for (auto index = start; index < limit; ++index)",
            "        __builtin_prefetch(&active_.bytes[static_cast<std::uint32_t>(state_activity_target(index)) >> 8], 1, 3);",
            "}",
            "#endif",
            "for (auto index = start; index < limit; ++index) {",
            "    const auto target = state_activity_target(index);",
            "    const auto logical = target >> 32;",
            "    if (logical / 8 == publisherWord) continue;",
            "    auto bits = static_cast<std::uint8_t>(target);",
            "    if (logical / 8 == writerWord) bits &= keepMask >> (8 * (logical % 8));",
            "    Sync::orByte(active_.bytes[static_cast<std::uint32_t>(target) >> 8], bits);",
            "}"
        });
        else addFunction(model.functions, "void", "activateState",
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

std::string computeFrame(partition::NodeId node, const Shape& shape)
{
    return (shape.guarded.fallback ? "GRHFallbackFrame_" : "GRHFrame_") + std::to_string(node);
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

// Segment-local change flags are OR reductions. Combine only adjacent slices
// with consecutive destinations and the same source limb and reduction.
void packBitPublications(std::span<Statement> statements)
{
    struct Slice {
        std::size_t src, index, offset, bit, slot, group, dst, cell;
    };
    const auto parse = [](ByteLine line, Slice& s) {
        if (!line.take("{\nauto next = static_cast<std::uint8_t>(((static_cast<std::uint32_t>(((")
            || !line.take("grh_runtime::loadBitIntLimb(grh_storage_") || !line.number(s.src)
            || !line.take("[") || !line.number(s.index) || !line.take("], ") || !line.number(s.offset)
            || !line.take("U) >> ") || !line.number(s.bit)
            || !line.take("U) & 0x1ULL))) & 0x1ULL));\ngrh_seg_chg_")
            || !line.number(s.slot) || !line.take("_") || !line.number(s.group)
            || !line.take(" |= static_cast<std::uint64_t>(next != grh_storage_")
            || !line.number(s.dst) || s.src == s.dst || !line.take("[") || !line.number(s.cell))
            return false;
        return line.rest == "]);\ngrh_storage_" + std::to_string(s.dst) + "[" + std::to_string(s.cell) + "] = next;\n}\n";
    };
    for (std::size_t i = 0; i + 8 <= statements.size(); ++i) {
        Slice first{};
        if (!parse({statements[i].code}, first) || first.bit > 56) continue;
        std::size_t j = 1;
        for (; j < 8; ++j) {
            Slice next{};
            if (!parse({statements[i + j].code}, next) || first.src != next.src || first.index != next.index ||
                first.offset != next.offset || first.bit + j != next.bit || first.slot != next.slot ||
                first.group != next.group || first.dst != next.dst || first.cell + j != next.cell)
                break;
        }
        if (j != 8) continue;
        statements[i].code = "grh_seg_chg_" + std::to_string(first.slot) + "_" + std::to_string(first.group) +
            " |= grh_runtime::publishBitBytes(&grh_storage_" + std::to_string(first.dst) + "[" +
            std::to_string(first.cell) + "], grh_runtime::loadBitIntLimb(grh_storage_" +
            std::to_string(first.src) + "[" + std::to_string(first.index) + "], " +
            std::to_string(first.offset) + "U) >> " + std::to_string(first.bit) + "U);\n";
        for (j = 1; j < 8; ++j) statements[i + j].code.clear();
        i += 7;
    }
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
    if (!dynamicCounts && !provenance) packBitPublications(statements);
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
            const auto type = computeFrame(node, shape);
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

struct WakeHintPlan {
    bool enabled = false;
    static constexpr float hotThresh = 0.35f;
    static constexpr float coldThresh = 0.05f;
    std::span<const float> nodeBlend{};
    std::span<const float> nodeMax{};
    std::span<const partition::NodeId> computeSlots{};

    static WakeHintPlan make(const Shape& shape, const partition::Schedule& schedule,
                             bool dynamicCounts, bool sampleState, bool provenance) noexcept {
        WakeHintPlan p;
        if (dynamicCounts || sampleState || provenance || shape.activity.perfCounters ||
            shape.activity.nodeWakeBlend.size() != schedule.nodes.size() ||
            shape.activity.nodeWakeMax.size() != schedule.nodes.size() ||
            !core::generationFlag("profile-branch-hints", true))
            return p;
        p.enabled = true;
        p.nodeBlend = shape.activity.nodeWakeBlend;
        p.nodeMax = shape.activity.nodeWakeMax;
        p.computeSlots = schedule.compute;
        return p;
    }

    bool isColdNode(partition::NodeId node) const noexcept {
        return enabled && node < nodeMax.size() && nodeMax[node] < coldThresh;
    }
    bool isHotNode(partition::NodeId node) const noexcept {
        return enabled && node < nodeBlend.size() && nodeBlend[node] >= hotThresh;
    }

    // Returns {pHotEstimate, pColdUpperBound} across compute slot span [slotBegin, slotEnd).
    // Uses a max/independence blend for pHotEstimate and an independence union across max workload
    // wake probabilities for pColdUpperBound so multi-WL hot spans avoid false-cold classification.
    std::pair<float, float> spanProbs(std::size_t slotBegin, std::size_t slotEnd) const noexcept {
        if (!enabled || slotBegin >= computeSlots.size()) return {0.0f, 1.0f};
        slotEnd = std::min(slotEnd, computeSlots.size());
        if (slotBegin >= slotEnd) return {0.0f, 1.0f};
        float maxBlend = 0.0f;
        double prodNotBlend = 1.0;
        double prodNotMax = 1.0;
        for (std::size_t s = slotBegin; s < slotEnd; ++s) {
            const auto n = computeSlots[s];
            const float pb = n < nodeBlend.size() ? nodeBlend[n] : 1.0f;
            const float pm = n < nodeMax.size() ? nodeMax[n] : 1.0f;
            if (pb > maxBlend) maxBlend = pb;
            prodNotBlend *= (1.0 - static_cast<double>(pb));
            prodNotMax *= (1.0 - static_cast<double>(pm));
        }
        const float indepBlend = static_cast<float>(1.0 - prodNotBlend);
        const float pHot = (maxBlend >= hotThresh) ? maxBlend
                         : (maxBlend >= 0.15f ? 0.5f * maxBlend + 0.5f * indepBlend : maxBlend);
        const float pColdUpper = static_cast<float>(1.0 - prodNotMax);
        return {pHot, pColdUpper};
    }

    std::string condForSpan(std::string cond, std::size_t slotBegin, std::size_t slotEnd,
                            int unguidedExpect) const {
        if (!enabled) {
            if (unguidedExpect == 0) return "__builtin_expect(" + cond + ", 0)";
            if (unguidedExpect == 1) return "__builtin_expect(" + cond + ", 1)";
            return cond;
        }
        const auto [pHot, pColdUpper] = spanProbs(slotBegin, slotEnd);
        if (pHot >= hotThresh) return "__builtin_expect(" + cond + ", 1)";
        if (pColdUpper < coldThresh) return "__builtin_expect(" + cond + ", 0)";
        return cond;
    }

    std::string condForNode(std::string cond, partition::NodeId node, int unguidedExpect) const {
        if (!enabled || node >= nodeBlend.size()) {
            if (unguidedExpect == 0) return "__builtin_expect(" + cond + ", 0)";
            if (unguidedExpect == 1) return "__builtin_expect(" + cond + ", 1)";
            return cond;
        }
        if (nodeBlend[node] >= hotThresh) return "__builtin_expect(" + cond + ", 1)";
        if (nodeMax[node] < coldThresh) return "__builtin_expect(" + cond + ", 0)";
        return cond;
    }
};

void addByteGuards(Code& groups, std::span<const std::string_view> gates, std::size_t begin,
                   std::size_t limit, bool dynamicCounts, bool allGated, bool uniformGate,
                   std::size_t firstSlot, std::size_t stopSlot,
                   std::span<const std::uint8_t> byteHasDirect = {},
                   const WakeHintPlan* wakeHints = nullptr)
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
            const bool hasDirectWord = !byteHasDirect.empty() &&
                std::any_of(byteHasDirect.begin() + i, byteHasDirect.begin() + i + 8,
                            [](std::uint8_t v) { return v != 0; });
            if (hasDirectWord) continue;
            const std::string actTest = "hasActivity(" + std::to_string(i / 8) + ")";
            const std::string guardedCond = wakeHints
                ? wakeHints->condForSpan(actTest, i * 8, (i + 8) * 8, 0)
                : ("__builtin_expect(" + actTest + ", 0)");
            wrap(i, i + 8, guardedCond,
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
    bool segmented = false;
    static constexpr char part = '\x1c', index = '\x1d', literal = '\x1e', group = '\x1f';
};

bool localIdentifier(std::string_view token)
{
    for (std::string_view prefix : {"grh_l_", "grh_load_", "grh_condition_", "grh_c_assembly_",
                                    "grh_active_mask_", "grh_chg_", "grh_diff_", "grh_next_", "grh_write_enabled_",
                                    "grh_value_changed_", "grh_state_changed_", "grh_write_",
                                    "grh_seg_chg_", "grh_seg_active_mask_",
                                    "grh_ps_wbnz_", "grh_ps_mat_", "grh_ps_popm_"}) {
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

SharedBody parseSharedBody(const Shape& shape, const Code& local, std::span<const ModelFunction> segments = {},
                           const Shape::NodeSegments* layout = nullptr, partition::NodeId node = partition::noNode)
{
    std::string text;
    // Include the frame layout, ABI and all segment bodies in one key.
    // A single renaming map spans field declarations, uses and the caller.
    std::size_t layoutEnd = 0;
    std::string frame, prefix;
    if (layout) {
        if (segments.size() != layout->ends.size() || segments.empty()) return {};
        frame = computeFrame(node, shape);
        prefix = "compute_node_" + std::to_string(node) + "_segment_";
        for (const auto& field : layout->fields) text += "    " + field + "\n";
        layoutEnd = text.size();
        text += SharedBody::part;
        text += segments.front().parameters;
        for (std::size_t i = 0; i < segments.size(); ++i) {
            if (segments[i].name != prefix + std::to_string(i) ||
                segments[i].parameters != segments.front().parameters) return {};
            text += SharedBody::part;
            for (const auto& line : segments[i].statements) text += line.code + "\n";
        }
        text += SharedBody::part;
    }
    for (const auto& statement : local) {
        text += statement.code;
        text += '\n';
    }
    for (const auto excluded : {"grh_task", "model_.", "std::string", "consteval",
            "grh_local_", "\"", "'", "has_event", "activeByte", "//", "/*", "\x1d", "\x1e", "\x1f"})
        if (text.find(excluded) != text.npos) return {};
    if (!layout && (text.find("compute_node_") != text.npos || text.find("frame.") != text.npos ||
                    text.find("grh_seg_") != text.npos || text.find(SharedBody::part) != text.npos)) return {};

    const bool decoder = text.find("grh_decode_selected_[") != text.npos;
    if (!decoder && text.find("constexpr") != text.npos) return {};
    if (!layout && !decoder) normalizeByteBits(text);
    std::unordered_map<std::string_view, std::size_t> locals;
    SharedBody body;
    body.segmented = layout != nullptr;
    body.key.reserve(text.size());
    const std::string_view src = text;
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto letter = [](char c) { return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    std::size_t publicationEnd = 0;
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
            if (layout && token == frame) {
                body.key += "GRHSharedFrame_";
                body.key += SharedBody::group;
                continue;
            }
            if (layout && token.starts_with("compute_node_")) {
                if (!token.starts_with(prefix) || token.size() == prefix.size() ||
                    token.substr(prefix.size()).find_first_not_of("0123456789") != token.npos ||
                    i + 1 >= src.size() || src[i] != '(') return {};
                body.key += "compute_shared_";
                body.key += SharedBody::group;
                body.key += "_seg_";
                body.key += token.substr(prefix.size());
                body.key += "(p";
                ++i;
                if (src[i] != ')') body.key += ", ";
                continue;
            }
            // Decoder lookup tables must still be constant expressions.
            if (token == "constexpr") {
                const auto end = src.find(';', i);
                if (end == src.npos) return {};
                body.key += src.substr(start, end + 1 - start);
                i = end + 1;
                continue;
            }
            if (token == "activateValue" || token == "activateState" ||
                token == "activateBackwardValue" || token == "activateBackwardState") {
                publicationEnd = src.find(')', i);
                if (publicationEnd == src.npos) return {};
            }
            if (!localIdentifier(token)) {
                if (token.starts_with("grh_condition_") || token.starts_with("grh_write_")) return {};
                if (token == "pendingByte" || token == "eligibleByte") body.usesPending = true;
                if (token == "again") body.usesAgain = true;
                body.key += token;
                continue;
            }
            const auto [it, inserted] = locals.try_emplace(token, locals.size());
            if (inserted && (token.starts_with("grh_condition_") || token.starts_with("grh_write_") ||
                             token.starts_with("grh_value_changed_") || token.starts_with("grh_state_changed_")) &&
                !before.ends_with("bool ")) return {};
            body.key += "grh_v" + std::to_string(it->second);
            continue;
        }
        if (i == src.size() || before.ends_with(".") || src[i] == '.') return {};
        if (start < layoutEnd || (layout && src.substr(i).starts_with("]{};"))) {
            body.key += token;
            continue;
        }
        const bool subscript = start >= 2 && before.ends_with("[") &&
            (src[i] == ']' || (decoder && src.substr(i).starts_with(" + row]"))) &&
            !before.ends_with("grh_bulk_values[") &&
            (letter(src[start - 2]) || digit(src[start - 2]) || src[start - 2] == ']');
        const bool word = (before.ends_with("activateWord(") || before.ends_with("activateBackward(")) &&
                          src[i] == ',';
        // Keep template sizes and byte counts part of the structural key.
        const bool fixed = (before.ends_with('<') && src[i] == '>') || src.substr(i).starts_with(" * sizeof(");
        const bool literal = !fixed && token != "0x0ULL" && token != "0x1ULL" &&
                             (token.ends_with('U') || token.ends_with("ULL"));
        const bool argument = start < publicationEnd && std::ranges::all_of(token, digit) &&
                              (src[i] == ',' || src[i] == ')') &&
                              (before.ends_with('(') || before.ends_with(", "));
        if (!literal && !subscript && !word && !argument) {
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
    std::size_t cacheGroup = 0;
};

std::vector<SharedCall> shareBodies(const Skeleton& model, const Shape& shape,
                                    std::span<const partition::NodeId> nodes, const std::vector<SharedBody>& bodies,
                                    std::vector<SharedGroup>& helpers, const std::vector<bool>& chainOrdered,
                                    std::span<const std::size_t> slotGroup)
{
    std::vector<SharedCall> calls(bodies.size());
    // Never use an outlined pair to lower the threshold for inline sites.
    std::vector<std::unordered_map<std::string_view, std::vector<std::size_t>>> cohorts(
        model.hierStateCut ? 2 * (std::max<std::size_t>(1, model.cacheGroups) + 1) :
        model.stateCut ? 2 * (shape.activity.transfers->workers.size() + 1) : 2);
    const auto key = [&](std::size_t slot) {
        return (model.stateCut ? slotGroup[slot] * 2 : 0) + bodies[slot].outlined;
    };
    for (std::size_t slot = 0; slot < bodies.size(); ++slot) {
        const auto& body = bodies[slot];
        if (!body.integers.empty() && body.key.size() >= (body.outlined ? 120 : 220))
            cohorts[key(slot)][body.key].push_back(slot);
    }
    std::size_t group = 0;
    for (std::size_t slot = 0; slot < bodies.size(); ++slot) {
        const auto& first = bodies[slot];
        const auto& pool = cohorts[key(slot)];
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
        const std::size_t maxFields = proto.segmented ? 1024 : proto.outlined ? (slots.size() >= 6 ? 384 : 96) :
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
            if (ch == SharedBody::group) {
                code += std::to_string(group);
                continue;
            }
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
                            if (b >= chainOrdered.size()) return false;
                            if (chainOrdered[b]) return true;
                            if (model.cacheGroups > 1 && shape.activity.byteIndex(site) == b) return true;
                            return b < shape.activity.taskEnd.size() / 8 &&
                                   shape.activity.taskEnd[b * 8] == shape.activity.taskEnd[site] &&
                                   (b + 1) * 8 <= shape.activity.taskEnd[site];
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
            // A producer's consecutive rows can occupy different numbers of
            // cells in each typed pool. Prove the stride for every row before
            // replacing a second subscript by a scaled index.
            if (subscript && match == fields.end() && maximum <= UINT32_MAX) {
                const auto scaled = std::ranges::find_if(fields, [&](const Field& field) {
                    if (!field.subscript || field.maximum > UINT32_MAX) return false;
                    const auto span = field.maximum - field.minimum;
                    const auto scale = (maximum - minimum) / span;
                    if ((scale != 2 && scale != 4 && scale != 8) || span * scale != maximum - minimum)
                        return false;
                    return std::ranges::all_of(slots, [&](auto site) {
                        const auto& row = bodies[site].integers;
                        return row[c].value - minimum ==
                               (row[field.column].value - field.bias - field.minimum) * scale;
                    });
                });
                if (scaled != fields.end()) {
                    const auto scale = (maximum - minimum) / (scaled->maximum - scaled->minimum);
                    code += "(static_cast<std::size_t>(p.f" + std::to_string(scaled->column) + ")";
                    if (scaled->minimum) code += " - " + std::to_string(scaled->minimum) + "U";
                    code += ") * " + std::to_string(scale) + "U + " + std::to_string(minimum) + "U";
                    continue;
                }
            }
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
        if (model.stateCut) helpers.back().cacheGroup = slotGroup[slot];
        if (!proto.usesAgain) {
            // A subscript can reuse a column first seen as a literal.
            for (const auto& field : fields)
                helpers.back().bounds.push_back({field.column, field.minimum, field.maximum});
        }
        helpers.back().pending = proto.usesPending;
        helpers.back().again = proto.usesAgain;
        // Every row must have a private prefix, a state-only write tail
        // and the same ordered boundary cells. No row can update them.
        const auto& guards = shape.stickyWrites.contains(nodes[slots.front()]) ?
            shape.stickyWrites : shape.privateWrites;
        const auto guard = guards.find(nodes[slots.front()]);
        if (!proto.usesPending && !proto.usesAgain && guard != guards.end() &&
            !guard->second.controls.empty() && std::ranges::all_of(slots, [&](auto site) {
                const auto found = guards.find(nodes[site]);
                return found != guards.end() && found->second.controls == guard->second.controls;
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
unsigned resolveGuardSharedStores(const Skeleton& model)
{
    if (const char* s = core::generationOption("guard-shared-stores"); s && *s) {
        char* end = nullptr;
        const auto v = std::strtoul(s, &end, 10);
        if (end && !*end) return static_cast<unsigned>(v);
    }
    return (model.cacheGroups > 1 && !model.hierStateCut) ? 1U : 0U;
}

// Guard unconditional silent stores on unchanged scalar boundary publications
// (e.g. Step-1 registerReadPort -> grh_storage_* + Sync::orByte(grh_incoming_[...]))
// with `if (__builtin_expect(next != dst, 0))` so unchanged reads (~95-99%) do
// ZERO stores and ZERO cross-CCD RFO invalidations.
std::size_t guardSilentStoresInText(std::string& code, bool allowStateDst, bool allStorageBlocks)
{
    constexpr std::string_view kBlockStartA = "{\nauto next = ";
    constexpr std::string_view kBlockStartB = "{\nconst auto next = ";
    if (code.find(kBlockStartA) == std::string::npos && code.find(kBlockStartB) == std::string::npos) return 0;

    std::string out;
    out.reserve(code.size() + 256);
    std::size_t pos = 0;
    std::size_t guardedCount = 0;
    const std::string_view sv = code;

    while (true) {
        const auto startA = sv.find(kBlockStartA, pos);
        const auto startB = sv.find(kBlockStartB, pos);
        const auto start = std::min(startA, startB);
        if (start == std::string_view::npos) {
            out.append(sv.substr(pos));
            break;
        }
        // Only match block boundaries at start of text or after newline.
        if (start > 0 && sv[start - 1] != '\n') {
            out.append(sv.substr(pos, start - pos + 1));
            pos = start + 1;
            continue;
        }
        // Find matching closing '}' for this block.
        int depth = 0;
        std::size_t close = std::string_view::npos;
        for (std::size_t k = start; k < sv.size(); ++k) {
            if (sv[k] == '{') ++depth;
            else if (sv[k] == '}') {
                if (--depth == 0) {
                    close = k;
                    break;
                }
            }
        }
        if (close == std::string_view::npos) {
            out.append(sv.substr(pos));
            break;
        }
        const std::size_t blockEnd = (close + 1 < sv.size() && sv[close + 1] == '\n') ? close + 2 : close + 1;
        const std::string_view block = sv.substr(start, close - start); // without trailing '}'

        // Parse lines inside block after "{\n".
        std::size_t cur = 2; // skip "{\n"
        auto nextLine = [&](std::string_view& line) -> bool {
            if (cur >= block.size()) return false;
            const auto nl = block.find('\n', cur);
            if (nl == std::string_view::npos) {
                line = block.substr(cur);
                cur = block.size();
            } else {
                line = block.substr(cur, nl - cur);
                cur = nl + 1;
            }
            return true;
        };

        std::string_view autoNextLine;
        bool matched = false;
        std::string replacement;

        if (nextLine(autoNextLine) &&
            (autoNextLine.starts_with("auto next = ") || autoNextLine.starts_with("const auto next = ")) &&
            autoNextLine.ends_with(';')) {
            std::string_view line;
            const std::size_t afterNext = cur;
            if (nextLine(line)) {
                // Pattern 2: `grh_chg_<id> |= static_cast<std::uint8_t>(next != grh_storage_<dst>);`
                // ONLY on `grh_storage_*` (never `grh_state_*`, preserving progsynth array-loop-opt).
                constexpr std::string_view kChgMid = " |= static_cast<std::uint8_t>(next != ";
                if (line.starts_with("grh_chg_") && line.ends_with(");")) {
                    const auto mid = line.find(kChgMid);
                    if (mid != std::string_view::npos) {
                        const auto flagName = line.substr(0, mid);
                        const auto dst = line.substr(mid + kChgMid.size(), line.size() - (mid + kChgMid.size()) - 2);
                        std::string_view storeLine;
                        if (dst.starts_with("grh_storage_") && nextLine(storeLine) &&
                            storeLine == std::string(dst) + " = next;" && cur == block.size()) {
                            replacement.reserve(block.size() + 64);
                            replacement += "{\n";
                            replacement += autoNextLine;
                            replacement += "\nif (__builtin_expect(next != ";
                            replacement += dst;
                            replacement += ", 0)) {\n";
                            replacement += flagName;
                            replacement += " = 1U;\n";
                            replacement += storeLine;
                            replacement += "\n}\n}";
                            if (close + 1 < sv.size() && sv[close + 1] == '\n') replacement += '\n';
                            matched = true;
                        }
                    }
                }

                // Pattern 1: maskedStore (`change_bit` / `change_mask`)
                if (!matched) {
                    cur = afterNext;
                    std::string_view diffLine;
                    std::string_view cmpLine;
                    if (nextLine(cmpLine)) {
                        if (cmpLine.starts_with("const auto grh_diff = next ^ ") && cmpLine.ends_with(';')) {
                            diffLine = cmpLine;
                            if (!nextLine(cmpLine)) cmpLine = {};
                        }
                        std::string_view dst;
                        bool hasChangeBit = false;
                        bool hasChangeMask = false;
                        constexpr std::string_view kBitNeq =
                            "const std::uint8_t change_bit = static_cast<std::uint8_t>(next != ";
                        constexpr std::string_view kBitXor =
                            "const std::uint8_t change_bit = static_cast<std::uint8_t>(next ^ ";
                        constexpr std::string_view kMaskNeq =
                            "const auto change_mask = -static_cast<std::uint64_t>(next != ";
                        if (cmpLine.starts_with(kBitNeq) && cmpLine.ends_with(");")) {
                            dst = cmpLine.substr(kBitNeq.size(), cmpLine.size() - kBitNeq.size() - 2);
                            hasChangeBit = true;
                        } else if (cmpLine.starts_with(kBitXor) && cmpLine.ends_with(");")) {
                            dst = cmpLine.substr(kBitXor.size(), cmpLine.size() - kBitXor.size() - 2);
                            hasChangeBit = true;
                        } else if (cmpLine.starts_with(kMaskNeq) && cmpLine.ends_with(");")) {
                            dst = cmpLine.substr(kMaskNeq.size(), cmpLine.size() - kMaskNeq.size() - 2);
                            hasChangeMask = true;
                        }
                        const bool validDst = !dst.empty() && dst.find(';') == std::string_view::npos &&
                            (dst.starts_with("grh_storage_") || (allowStateDst && dst.starts_with("grh_state_")));
                        if (validDst) {
                            std::string_view optLine;
                            bool hasCountChange = false;
                            std::string_view storeLine;
                            bool haveStore = false;
                            while (nextLine(optLine)) {
                                if (!hasChangeMask &&
                                    optLine == "const auto change_mask = -static_cast<std::uint64_t>(change_bit);") {
                                    hasChangeMask = true;
                                    continue;
                                }
                                if (!hasCountChange && optLine == "grh_count_changed |= change_mask != 0;") {
                                    hasCountChange = true;
                                    continue;
                                }
                                if (optLine.size() == dst.size() + 8 && optLine.starts_with(dst) &&
                                    optLine.ends_with(" = next;")) {
                                    storeLine = optLine;
                                    haveStore = true;
                                }
                                break;
                            }
                            if (haveStore) {
                                const std::string_view updates = block.substr(cur);
                                const bool wantBlock = allStorageBlocks ||
                                    autoNextLine.find("grh_state_") != std::string_view::npos ||
                                    updates.find("grh_incoming_[") != std::string_view::npos ||
                                    updates.find("Sync::orByte(active_[") != std::string_view::npos;
                                // Verify every non-empty line in updates is gated by change_bit / change_mask / grh_diff
                                // (or control-flow delimiters inside an `if (change_mask != 0)` block).
                                bool updatesSafe = wantBlock;
                                if (updatesSafe && !updates.empty()) {
                                    int guardIfDepth = 0;
                                    std::size_t uPos = 0;
                                    while (uPos < updates.size()) {
                                        const auto uNl = updates.find('\n', uPos);
                                        const auto uLine = (uNl == std::string_view::npos)
                                            ? updates.substr(uPos)
                                            : updates.substr(uPos, uNl - uPos);
                                        uPos = (uNl == std::string_view::npos) ? updates.size() : uNl + 1;
                                        const auto firstNonWs = uLine.find_first_not_of(" \t");
                                        if (firstNonWs == std::string_view::npos) continue;
                                        const auto trimmed = uLine.substr(firstNonWs);
                                        if (trimmed.find("change_bit") != std::string_view::npos ||
                                            trimmed.find("change_mask") != std::string_view::npos ||
                                            trimmed.find("grh_diff") != std::string_view::npos) {
                                            for (char ch : trimmed) {
                                                if (ch == '{') ++guardIfDepth;
                                                else if (ch == '}') --guardIfDepth;
                                            }
                                            continue;
                                        }
                                        if (guardIfDepth > 0) {
                                            for (char ch : trimmed) {
                                                if (ch == '{') ++guardIfDepth;
                                                else if (ch == '}') --guardIfDepth;
                                            }
                                            continue;
                                        }
                                        updatesSafe = false;
                                        break;
                                    }
                                    if (guardIfDepth != 0) updatesSafe = false;
                                }
                                if (updatesSafe) {
                                    replacement.reserve(block.size() + 128);
                                    replacement += "{\n";
                                    replacement += autoNextLine;
                                    replacement += "\nif (__builtin_expect(next != ";
                                    replacement += dst;
                                    replacement += ", 0)) {\n";
                                    if (hasChangeBit)
                                        replacement += "[[maybe_unused]] constexpr std::uint8_t change_bit = 1U;\n";
                                    if (hasChangeMask)
                                        replacement += "[[maybe_unused]] constexpr std::uint64_t change_mask = UINT64_MAX;\n";
                                    if (!diffLine.empty()) {
                                        replacement += diffLine;
                                        replacement += '\n';
                                    }
                                    if (hasCountChange)
                                        replacement += "grh_count_changed = true;\n";
                                    replacement += storeLine;
                                    replacement += '\n';
                                    replacement += updates;
                                    replacement += "}\n}";
                                    if (close + 1 < sv.size() && sv[close + 1] == '\n') replacement += '\n';
                                    matched = true;
                                }
                            }
                        }
                    }
                }
            }
        }

        out.append(sv.substr(pos, start - pos));
        if (matched) {
            out.append(replacement);
            ++guardedCount;
        } else {
            out.append(sv.substr(start, blockEnd - start));
        }
        pos = blockEnd;
    }

    if (guardedCount > 0) code = std::move(out);
    return guardedCount;
}

void guardComputeSilentStores(std::vector<ModelFunction>& functions, unsigned guardMode, std::size_t threads)
{
    const bool allStorage = (guardMode >= 2U);
    simplify::parallelFor(functions.size(), threads, [&](std::size_t idx) {
        auto& fn = functions[idx];
        if (!fn.name.starts_with("p_compute_batch_") && !fn.name.starts_with("compute_node_")) return;
        for (auto& stmt : fn.statements)
            guardSilentStoresInText(stmt.code, /*allowStateDst=*/false, allStorage);
    });
}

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

std::string_view forwardAccumulator(ByteLine line)
{
    std::size_t index;
    if ((!line.take("Sync::orByte(") && !line.take("grh_runtime::Sync<false>::orByte(")) ||
        (!line.take("grh_incoming_[") && !line.take("active_[")) ||
        !line.number(index) || !line.take("], ")) return {};
    const bool shifted = line.take("static_cast<std::uint8_t>((");
    const auto begin = line.rest;
    if (!line.take("grh_active_mask_") || !line.number(index) || !line.take("_") || !line.number(index))
        return {};
    const auto name = begin.substr(0, begin.size() - line.rest.size());
    if (shifted && (!line.take(") >> ") || !line.number(index) || index >= 64 || !line.take(")"))) return {};
    if (line.take(" & ") && (!line.number(index) || !line.take("U"))) return {};
    return line.rest == ");" ? name : std::string_view{};
}

void guardEmptyPublications(Code& body)
{
    for (auto& statement : body) {
        auto& code = statement.code;
        if (code.find("grh_active_mask_") == code.npos || code.find("::orByte(") == code.npos) continue;
        ByteLine lines{code};
        std::string result;
        auto pending = lines.rest;
        while (!lines.rest.empty()) {
            const auto begin = lines.rest;
            const auto first = forwardAccumulator({lines.line()});
            if (first.empty()) continue;
            std::array<std::string_view, 4> masks{first};
            std::size_t count = 1;
            const auto afterFirst = lines.rest;
            bool overflow = false;
            while (!lines.rest.empty()) {
                auto next = lines;
                const auto name = forwardAccumulator({next.line()});
                if (name.empty()) break;
                if (std::ranges::find(masks, name) == masks.end()) {
                    if (count == masks.size()) overflow = true;
                    else masks[count++] = name;
                }
                lines = next;
            }
            if (overflow || afterFirst.size() == lines.rest.size()) continue;
            std::sort(masks.begin(), masks.begin() + count);
            result += pending.substr(0, pending.size() - begin.size());
            result += "if ((";
            for (std::size_t mask = 0; mask < count; ++mask) {
                if (mask) result += " | ";
                result += masks[mask];
            }
            result += ") != 0) {\n";
            result += begin.substr(0, begin.size() - lines.rest.size());
            if (result.back() != '\n') result += '\n';
            result += "}\n";
            pending = lines.rest;
        }
        if (!result.empty()) {
            result += pending;
            code = std::move(result);
        }
    }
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

progsynth::RearmCertificate certifySharedRearm(const SharedGroup& helper)
{
    progsynth::RearmCertificate cert;
    if (!helper.masked || helper.pending || helper.again ||
        helper.code.find(SharedBody::part) != std::string::npos) {
        return cert;
    }
    const std::string_view code = helper.code;
    cert.fixedIterationMask = !helper.pending;
    cert.noIntermediateDrain = (code.find("Sync::drain") == std::string_view::npos) &&
                               (code.find("grh_incoming_") == std::string_view::npos);
    cert.noIntermediateClear = (code.find("clearByte") == std::string_view::npos);
    cert.noInterveningRelease = (code.find("runtime_.") == std::string_view::npos) &&
                                (code.find("mt_pool_.") == std::string_view::npos) &&
                                (code.find("memory_order") == std::string_view::npos) &&
                                (code.find(".store(") == std::string_view::npos) &&
                                (code.find(".publish(") == std::string_view::npos);
    cert.noExceptionalExit = (code.find("throw") == std::string_view::npos) &&
                             (code.find("return") == std::string_view::npos) &&
                             (code.find("continue") == std::string_view::npos) &&
                             (code.find("std::exit") == std::string_view::npos);

    // Verify every active_[ reference is exclusively a standalone void-discarded
    // Sync::orByte(active_[...], ...) statement (no loadByte, no hasActivity, no return-value use).
    bool oldUnused = !helper.again && (code.find("orBackwardByte") == std::string_view::npos);
    bool noObs = (code.find("loadByte") == std::string_view::npos) &&
                 (code.find("hasActivity") == std::string_view::npos) &&
                 (code.find("grh_incoming_") == std::string_view::npos);
    std::size_t orByteCount = 0;
    constexpr std::string_view kActive = "active_[";
    constexpr std::array<std::string_view, 3> kOrBytePrefixes{
        "Sync::orByte(",
        "grh_runtime::Sync<false>::orByte(",
        "grh_runtime::Sync<true>::orByte("
    };
    for (std::size_t pos = 0; (pos = code.find(kActive, pos)) != std::string_view::npos; pos += kActive.size()) {
        std::size_t matchedPrefixLen = 0;
        for (auto pfx : kOrBytePrefixes) {
            if (pos >= pfx.size() && code.substr(pos - pfx.size(), pfx.size()) == pfx) {
                matchedPrefixLen = pfx.size();
                break;
            }
        }
        if (matchedPrefixLen == 0) {
            noObs = false;
            break;
        }
        const std::size_t callStart = pos - matchedPrefixLen;
        std::size_t prev = callStart;
        while (prev > 0 && (code[prev - 1] == ' ' || code[prev - 1] == '\t' ||
                            code[prev - 1] == '\n' || code[prev - 1] == '\r')) {
            --prev;
        }
        if (prev > 0) {
            const char ch = code[prev - 1];
            if (ch != ';' && ch != '{' && ch != '}' && ch != ')') {
                oldUnused = false;
                break;
            }
        }
        ++orByteCount;
    }
    cert.oldValueUnused = oldUnused;
    cert.noIntermediateObservation = noObs;
    cert.guardsPreserved = true;
    cert.atomicProtocolPreserved = true;
    cert.valid = (orByteCount > 0) && cert.fixedIterationMask && cert.oldValueUnused &&
                 cert.noIntermediateObservation && cert.noIntermediateDrain &&
                 cert.noIntermediateClear && cert.noInterveningRelease &&
                 cert.noExceptionalExit && cert.guardsPreserved && cert.atomicProtocolPreserved;
    return cert;
}

void emitSharedHelpers(Skeleton& model, std::vector<SharedGroup>& helpers)
{
    auto& functions = model.functions;
    std::size_t memoBudget = 1U << 20;
    for (std::size_t group = 0; group < helpers.size(); ++group) {
        auto& helper = helpers[group];
        if (!(helper.single || helper.masked || helper.sparse || helper.bytes)) continue;
        std::optional<progsynth::MaskedLoopSpecialization> maskedSpec;
        if (!helper.pending && !helper.again && helper.code.find(SharedBody::part) == std::string::npos) {
            const auto rearmCert = certifySharedRearm(helper);
            if (helper.masked) {
                maskedSpec = progsynth::trySpecializeSharedMaskedLoop(
                    helper.code, helper.declaration, helper.table, helper.wideMask, rearmCert);
            }
            if (auto hist = progsynth::trySpecializeSharedHistogram(
                    helper.code, helper.declaration, helper.table, &rearmCert))
                helper.code = std::move(*hist);
        }
        const auto firstHelper = functions.size();
        model.privateMembers.push_back(std::move(helper.declaration));
        const auto id = std::to_string(group);
        const auto type = "SharedParams_" + id;
        std::string extra;
        if (helper.pending) extra += ", std::uint8_t& pendingByte, std::uint8_t eligibleByte";
        if (helper.again) extra += ", bool& again";
        const auto rows = "const " + type + "* __restrict__ grh_rows" + extra;
        if (helper.code.find(SharedBody::part) != std::string::npos) {
            std::string_view remaining = helper.code;
            const auto take = [&]() {
                const auto end = remaining.find(SharedBody::part);
                auto part = std::string(remaining.substr(0, end));
                remaining.remove_prefix(end + 1);
                return part;
            };
            auto fields = take();
            if (!fields.empty())
                model.declarations.push_back("struct GRHSharedFrame_" + id + " {\n" + fields + "};");
            const auto params = take();
            const auto signature = "const " + type + "& __restrict__ p" + (params.empty() ? "" : ", " + params);
            for (std::size_t i = 0; remaining.find(SharedBody::part) != remaining.npos; ++i)
                addFunction(functions, "[[gnu::noinline]] void", "compute_shared_" + id + "_seg_" +
                            std::to_string(i), signature, {take()});
            helper.code = std::string(remaining);
        }
        const auto& code = helper.code;
        const unsigned guardMode = resolveGuardSharedStores(model);
        auto guardedCode = code;
        if (guardMode >= 1U && !helper.again)
            guardSilentStoresInText(guardedCode, /*allowStateDst=*/true, /*allStorageBlocks=*/true);
        if (helper.single)
            addFunction(functions, "[[gnu::noinline]] void", "compute_shared_" + id,
                        "const " + type + "& __restrict__ p" + extra,
                        {guardMode >= 1U && !helper.again ? guardedCode : code});
        if (helper.masked) {
            Code loop;
            auto row = code;
            // Memoized rows share a mutable cache across invocations of this helper.
            if (model.simThreads == 1 && !helper.again && !helper.controls) {
                if (!skeleton_detail::cacheByteRow(model, row, helper.bounds, group, memoBudget))
                    skeleton_detail::packByteStores(model, row, helper.bounds);
            }
            if (helper.pending) {
                if (guardMode >= 1U && !helper.again)
                    guardSilentStoresInText(row, /*allowStateDst=*/true, /*allStorageBlocks=*/true);
                // A publication may wake a later eligible bit in this run.
                loop = {"unsigned grh_done = 0;",
                        "while (const unsigned grh_m = (pendingByte & grh_run_mask) & ~grh_done) {",
                        "    const auto grh_b = static_cast<unsigned>(__builtin_ctz(grh_m));",
                        "    grh_done |= 1U << grh_b;",
                        "    const auto& p = grh_rows[grh_b - grh_bit0];", std::move(row), "}"};
            } else if (maskedSpec) {
                if (!maskedSpec->preamble.empty()) loop.emplace_back(std::move(maskedSpec->preamble));
                loop.emplace_back("do {");
                loop.emplace_back(helper.wideMask
                    ? "    const auto& p = grh_rows[static_cast<unsigned>(__builtin_ctzll(grh_m))];"
                    : "    const auto& p = grh_rows[static_cast<unsigned>(__builtin_ctz(grh_m))];");
                loop.emplace_back(std::move(maskedSpec->rowBody));
                loop.emplace_back(helper.wideMask ? "    grh_m &= grh_m - 1ULL;" : "    grh_m &= grh_m - 1U;");
                loop.emplace_back("} while (grh_m);");
                if (!maskedSpec->epilogue.empty()) loop.emplace_back(std::move(maskedSpec->epilogue));
            } else {
                if (!helper.again) {
                    if (helper.wideMask) {
                        auto preamble = packSharedTags(model, row);
                        if (!preamble.empty()) loop.emplace_back(std::move(preamble));
                    }
                    if (guardMode >= 1U)
                        guardSilentStoresInText(row, /*allowStateDst=*/true, /*allStorageBlocks=*/true);
                    guardSharedPublications(row);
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
                guardMode >= 1U && !helper.again ? guardedCode : code, "    grh_m &= grh_m - 1U;", "} while (grh_m);"});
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
                guardMode >= 1U && !helper.again ? guardedCode : code, "            grh_m &= grh_m - 1U;", "        } while (grh_m);", "    }", "}"});
        for (auto i = firstHelper; i < functions.size(); ++i) functions[i].cacheGroup = helper.cacheGroup;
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
    const WakeHintPlan* wakeHints = nullptr;

    std::string wrapWordTest(std::string test, std::size_t firstWord, std::size_t endWord) const {
        if (!wakeHints || !wakeHints->enabled) return test;
        return wakeHints->condForSpan(std::move(test), firstWord * activityWordBits,
                                      endWord * activityWordBits, -1);
    }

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
            const auto test = wrapWordTest(
                "hasActivity<" + std::to_string(words) + ">(" + std::to_string(group->firstWord) + ")",
                group->firstWord, group->endWord);
            body[group->firstCall].code.insert(group->prefix, "if (" + test + ") {\n");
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
            call += "if (" + wrapWordTest("hasActivity(" + std::to_string(firstWord) + ")", firstWord, firstWord + 1) + ") ";
        else if (aligned)
            call += "if (" + wrapWordTest("hasActivity<" + std::to_string(endWord - firstWord) + ">(" +
                    std::to_string(firstWord) + ")", firstWord, endWord) + ") ";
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

enum class W13PublicationPlanesMode : std::uint8_t { Fixed2, Fixed3, Fixed4, Auto };

W13PublicationPlanesMode resolveW13PublicationPlanesMode() noexcept
{
    const char* raw = core::generationOption("w13-publication-planes");
    if (!raw || !*raw) return W13PublicationPlanesMode::Fixed2;
    const std::string_view sv(raw);
    if (sv == "auto" || sv == "AUTO") return W13PublicationPlanesMode::Auto;
    if (sv == "3") return W13PublicationPlanesMode::Fixed3;
    if (sv == "4") return W13PublicationPlanesMode::Fixed4;
    return W13PublicationPlanesMode::Fixed2;
}

struct PublicationPlanes {
    struct Span {
        std::size_t begin = partition::noNode, length = 0, width = 0;
    };
    std::vector<Span> spans;
    static constexpr std::size_t maxLimit = 4;
    std::vector<std::array<std::size_t, maxLimit>> offsets;

    std::string address(std::size_t byte, std::size_t plane) const {
        return "grh_incoming_[" + std::to_string(offsets[byte][plane]) + "]";
    }

    std::string load(std::size_t byte) const {
        auto result = "Sync::loadByte(active_[" + std::to_string(byte) + "])";
        if (byte >= offsets.size() || offsets[byte][0] == partition::noNode) return result;
        for (std::size_t i = 0; i < maxLimit && offsets[byte][i] != partition::noNode; ++i)
            result += " | " + address(byte, i);
        return "(" + result + ")";
    }

    void prependDrain(Code& body, std::size_t task, bool paired) const {
        if (spans.empty()) return;
        const auto [begin, length, width] = spans[task];
        if (!width) return;
        // Every byte of the span is private to the same consumer, even
        // where a particular plane has no publishers.
        const auto first = std::to_string(begin);
        const auto size = std::to_string(length);
        std::string code = "{\n    auto* dst = &active_[" + first + "];\n";
        for (std::size_t i = 0; i < width; ++i) {
            const auto src = "src" + std::to_string(i);
            code += "    auto* " + src + " = &" + address(begin, i) + ";\n";
        }
        if (paired && width >= 2) {
            for (std::size_t i = 0; i < width; i += 2) {
                if (i + 1 < width)
                    code += "    Sync::drain<" + size + ">(dst, src" + std::to_string(i) + ", src" +
                            std::to_string(i + 1) + ");\n";
                else
                    code += "    Sync::drain<" + size + ">(dst, src" + std::to_string(i) + ");\n";
            }
        } else {
            for (std::size_t i = 0; i < width; ++i)
                code += "    Sync::drain<" + size + ">(dst, src" + std::to_string(i) + ");\n";
        }
        body.insert(body.begin(), code + "}");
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

    const bool byPart = model.cacheGroups > 1 && !activity.taskBytes.empty();
    std::vector<std::size_t> consumer(byPart ? activity.taskBytes.size() : owner.size() / 8, partition::noNode);
    for (std::size_t slot = 0; slot < owner.size(); ++slot) {
        if (byPart) consumer[activity.byteIndex(slot)] = owner[slot];
        else if (slot % 8 == 7 && owner[slot] == owner[slot - 7]) consumer[slot / 8] = owner[slot];
    }
    constexpr std::string_view prefix = "Sync::orByte(active_[";
    constexpr std::string_view relaxed = "grh_runtime::Sync<false>::orByte(active_[";
    const bool split = byPart && model.cacheGroups == 2;
    const auto remote = [&](std::size_t byte, std::size_t task) {
        const auto cores = model.simThreads / model.cacheGroups;
        return tasks[task].thread / cores != tasks[consumer[byte]].thread / cores;
    };
    const auto visit = [&](auto handle) {
        for (auto [task, code] : bodies) {
            for (auto& statement : *code) {
                auto& text = statement.code;
                for (std::size_t pos = 0; pos < text.size();) {
                    const auto atomic = text.find(prefix, pos);
                    pos = split ? std::min(atomic, text.find(relaxed, pos)) : atomic;
                    if (pos == text.npos) break;
                    const auto length = pos == atomic ? prefix.size() : relaxed.size();
                    const auto start = pos;
                    pos += length;
                    // Only rewrite complete generated call statements. In
                    // particular, a quoted diagnostic can contain this text.
                    const auto before = std::string_view(text).substr(0, start);
                    const auto last = before.find_last_not_of(" \t");
                    if (last != before.npos && before[last] != '\n') continue;
                    ByteLine cursor{std::string_view(text).substr(pos)};
                    std::size_t byte;
                    if (!cursor.number(byte) || !cursor.take("],") || byte >= consumer.size()) continue;
                    if (consumer[byte] == task || consumer[byte] == partition::noNode) continue;
                    if (start != atomic && !remote(byte, task)) continue;
                    pos = start + handle(byte, task, text, start, length);
                }
            }
        }
    };
    std::vector<std::map<std::size_t, std::size_t>> counts(consumer.size());
    std::vector<bool> receives(tasks.size());
    visit([&](auto byte, auto task, auto&, auto, auto length) {
        ++counts[byte][task];
        if (split && remote(byte, task)) receives[consumer[byte]] = true;
        return length;
    });
    std::vector<bool> atomicRemote(consumer.size());
    PublicationPlanes result;
    result.spans.resize(tasks.size());
    const auto planesMode = resolveW13PublicationPlanesMode();
    std::vector<std::size_t> consumerSpanLen;
    if (planesMode == W13PublicationPlanesMode::Auto) {
        consumerSpanLen.assign(tasks.size(), 0);
        for (const auto& task : tasks) {
            std::size_t seen = 0;
            std::size_t len = 0;
            const auto stop = task.slotBegin + task.slotCount;
            for (auto slot = task.slotBegin; slot < stop; slot = (slot / 8 + 1) * 8) {
                const auto byte = byPart ? activity.byteIndex(slot) : slot / 8;
                if (byte >= consumer.size() || consumer[byte] != task.id) continue;
                if (seen == 0 && counts[byte].empty()) continue;
                ++seen;
                if (!counts[byte].empty()) len = seen;
            }
            consumerSpanLen[task.id] = len;
        }
    }

    struct Chain {
        std::vector<std::size_t> tasks;
        std::size_t weight = 0;
    };
    for (std::size_t b = 0; b < counts.size(); ++b) {
        if (counts[b].empty()) continue;
        std::vector<std::pair<std::size_t, std::size_t>> row(counts[b].begin(), counts[b].end());
        std::ranges::stable_sort(row, std::greater{}, [](const auto& item) { return item.second; });
        std::vector<Chain> chains;
        const bool clustered = receives[consumer[b]];
        for (auto [task, sites] : row) {
            // A projected mode can omit an intermediate task. Checking
            // adjacent pairs alone would then leave a hole in the proof.
            auto it = std::ranges::find_if(chains, [&](const auto& chain) {
                if (clustered && remote(b, task) != remote(b, chain.tasks.front())) return false;
                return std::ranges::all_of(chain.tasks, [&](auto other) { return order.ordered(other, task); });
            });
            if (it == chains.end()) it = chains.emplace(it);
            it->tasks.push_back(task);
            it->weight += sites;
        }
        std::ranges::stable_sort(chains, std::greater{}, &Chain::weight);
        // Reuse the site counters as a task-to-plane map for the second pass.
        counts[b].clear();
        auto& span = result.spans[consumer[b]];
        if (clustered) {
            const auto local = std::ranges::find_if(chains, [&](const auto& chain) {
                return !remote(b, chain.tasks.front());
            });
            std::size_t remoteChains = 0;
            for (auto chain = chains.begin(); chain != chains.end(); ++chain) {
                const bool distant = remote(b, chain->tasks.front());
                if (!distant && chain != local) continue;
                if (distant) ++remoteChains;
                const std::size_t plane = distant ? 0 : 1;
                for (auto task : chain->tasks) counts[b].emplace(task, plane);
                span.width = std::max(span.width, plane + 1);
            }
            atomicRemote[b] = remoteChains > 1;
            continue;
        }
        std::size_t allowedPlanes = 2;
        if (planesMode == W13PublicationPlanesMode::Fixed3) {
            allowedPlanes = 3;
        } else if (planesMode == W13PublicationPlanesMode::Fixed4) {
            allowedPlanes = 4;
        } else if (planesMode == W13PublicationPlanesMode::Auto &&
                   chains.size() >= 3 && consumerSpanLen[consumer[b]] <= 16) {
            const std::size_t spilled3 = chains[2].weight;
            const std::size_t spilled4 = (chains.size() >= 4) ? chains[3].weight : 0;
            if (spilled3 + spilled4 >= 4)
                allowedPlanes = (chains.size() >= 4 && (spilled4 >= 2 || spilled3 < 4)) ? 4 : 3;
        }
        const auto width = std::min(allowedPlanes, chains.size());
        for (std::size_t i = 0; i < width; ++i)
            for (auto task : chains[i].tasks) counts[b].emplace(task, i);
        span.width = std::max(span.width, width);
    }

    // Pack the planes of each consumer side by side, keeping successive
    // consumers on separate cache lines. All indices are folded at emission.
    result.offsets.resize(consumer.size());
    for (auto& row : result.offsets) row.fill(partition::noNode);
    std::size_t size = 0;
    std::vector<std::size_t> parts;
    for (const auto& task : tasks) {
        auto& span = result.spans[task.id];
        if (!span.width) continue;
        parts.clear();
        const auto stop = task.slotBegin + task.slotCount;
        for (auto slot = task.slotBegin; slot < stop; slot = (slot / 8 + 1) * 8) {
            const auto byte = byPart ? activity.byteIndex(slot) : slot / 8;
            if (byte >= consumer.size() || consumer[byte] != task.id) continue;
            if (parts.empty() && counts[byte].empty()) continue;
            parts.push_back(byte);
            if (!counts[byte].empty()) span.length = parts.size();
        }
        span.begin = parts.front();
        size = (size + 63) / 64 * 64;
        for (std::size_t i = 0; i < span.width; ++i) {
            if (receives[task.id] && i) size = (size + 63) / 64 * 64;
            for (std::size_t index = 0; index < span.length; ++index)
                result.offsets[parts[index]][i] = size++;
        }
    }
    if (!size) return {};
    visit([&](auto byte, auto task, auto& text, auto pos, auto length) {
        const auto it = counts[byte].find(task);
        if (it == counts[byte].end()) return length;
        const auto sync = it->second == 0 && atomicRemote[byte] ? "Sync::orByte(" : "grh_runtime::Sync<false>::orByte(";
        const auto replacement = sync + result.address(byte, it->second);
        text.replace(pos, length + std::to_string(byte).size() + 1, replacement);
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

void coalesceRouteOrRunsInText(std::string& text, const ActivityPlan& activity);

struct ReaderSignals {
    std::vector<Code> entry;
    bool usesPullLines = false;

    void plan(Skeleton& model, const partition::Schedule& schedule, const ActivityPlan& activity,
              const std::vector<std::vector<std::size_t>>& fastPred)
    {
        if (model.cacheGroups <= 1 || activity.taskBytes.empty() || activity.dynamicCounts ||
            activity.perfCounters || model.sampleState || model.stateCut) return;
        const auto publish = std::ranges::find(model.functions, "activateValue", &ModelFunction::name);
        if (publish == model.functions.end() ||
            publish->parameters != "std::size_t value, std::size_t first, std::size_t last") return;
        const auto& tasks = schedule.mtasks->tasks;
        const std::size_t taskCount = tasks.size();
        const std::size_t ccdCount = std::max<std::size_t>(1, model.cacheGroups);
        const std::size_t ccdSize = std::max<std::size_t>(1, model.simThreads / ccdCount);
        std::vector<std::size_t> owner(schedule.compute.size());
        std::vector<std::size_t> taskCcd(taskCount, 0);
        for (const auto& task : tasks) {
            std::fill_n(owner.begin() + task.slotBegin, task.slotCount, task.id);
            taskCcd[task.id] = std::min(ccdCount - 1, task.thread / ccdSize);
        }

        const bool forcePullLines = core::generationFlag("force-pull-lines", false);
        const bool pullLineMode = core::generationFlag("hot-classify", true) && core::generationFlag("pull-edges", true) &&
                                  (activity.hotPlan.has_value() || forcePullLines);

        // Compute exact directed Fast reachability bitset on projected MTask DAG (never symmetric MTaskOrder!).
        const std::size_t reachWords = (taskCount + 63) / 64;
        std::vector<std::uint64_t> fastReaches(taskCount * reachWords, 0);
        const auto isReach = [&](std::size_t p, std::size_t c) -> bool {
            return p < c && ((fastReaches[p * reachWords + (c >> 6)] >> (c & 63)) & 1ULL) != 0;
        };
        if (pullLineMode && taskCount > 1) {
            std::vector<std::vector<std::size_t>> succ(taskCount);
            for (std::size_t c = 0; c < taskCount; ++c)
                for (const auto p : fastPred[c]) succ[p].push_back(c);
            for (std::size_t p = taskCount; p-- > 0;) {
                auto* rowP = &fastReaches[p * reachWords];
                for (const auto c : succ[p]) {
                    rowP[c >> 6] |= std::uint64_t{1} << (c & 63);
                    const auto* rowC = &fastReaches[c * reachWords];
                    for (std::size_t w = 0; w < reachWords; ++w) rowP[w] |= rowC[w];
                }
            }
        }

        if (!pullLineMode) {
            // Exact Phase-2 legacy ReaderSignals fallback when -gen-hot-classify=0 or -gen-pull-edges=0.
            std::map<std::size_t, std::size_t> sources;
            std::vector<std::size_t> uses(activity.valueFallbacks.size());
            for (std::size_t index = 0; index < activity.values.size(); ++index) {
                const auto row = activity.values[index].fallback;
                if (row == partition::noNode) continue;
                const auto& table = activity.valueFallbacks[row];
                if (table.backward || table.words.size() < 32 || table.words.size() > 128) continue;
                const auto producer = schedule.boundaries[index].producer;
                const auto slot = producer == partition::noNode ? partition::noNode : activity.slots[producer];
                const auto task = slot == partition::noNode || std::ranges::binary_search(
                    table.words, slot / activityWordBits, {}, &ActivityPlan::WordMask::word) ? partition::noNode : owner[slot];
                ++uses[row];
                const auto [it, inserted] = sources.try_emplace(row, task);
                if (!inserted && it->second != task) it->second = partition::noNode;
            }
            std::erase_if(sources, [&](const auto& item) { return item.second == partition::noNode || uses[item.first] < 2; });
            std::map<ActivityPlan::WordMask, std::size_t> frequency;
            for (const auto& source : sources)
                for (const auto& word : activity.valueFallbacks[source.first].words) ++frequency[word];
            using Target = std::tuple<std::size_t, std::size_t, unsigned>;
            std::map<Target, std::string> readers;
            std::string dispatch;
            for (const auto& [row, producer] : sources) {
                const auto& words = activity.valueFallbacks[row].words;
                const std::size_t common = std::ranges::count_if(words, [&](const auto& word) {
                    return frequency.at(word) > 1;
                });
                if (common * 8 < words.size() * 7) continue;
                const auto flag = "grh_signal_" + std::to_string(row);
                std::map<std::pair<std::size_t, std::size_t>, unsigned> targets;
                for (const auto& rawWord : words) {
                    const auto word = activity.effectiveWordMask(rawWord);
                    for (auto bits = word.mask; bits; bits &= bits - 1) {
                        const auto slot = word.word * activityWordBits + std::countr_zero(bits);
                        targets[{owner.at(slot), activity.byteIndex(slot)}] |= 1U << (slot % 8);
                    }
                }
                if (targets.empty() || targets.begin()->first.first < producer) continue;
                if (entry.empty()) entry.resize(taskCount);
                model.privateMembers.emplace_back("alignas(64) bool " + flag + " = false;");
                entry[producer].emplace_back(flag + " = false;");
                dispatch += "case " + std::to_string(row) + ":\n";
                dispatch += "    if (last != " + std::to_string(words.size()) + ") break;\n";
                dispatch += "    " + flag + " = true;\n";
                for (auto [target, mask] : targets) {
                    const auto [task, byte] = target;
                    if (task == producer) {
                        dispatch += "    Sync::orByte(active_[" + std::to_string(byte) + "], " + std::to_string(mask) + ");\n";
                        continue;
                    }
                    auto& condition = readers[{task, byte, mask}];
                    if (!condition.empty()) condition += " | ";
                    condition += flag;
                }
                dispatch += "    return;\n";
            }
            if (entry.empty()) return;
            model.privateMembers.emplace_back("bool grh_pull_ = false;");
            publish->statements.insert(publish->statements.begin(),
                "if (grh_pull_ && first == 0) switch (value) {\n" + dispatch + "}");
            for (const auto& [target, condition] : readers) {
                const auto [task, byte, mask] = target;
                entry[task].emplace_back("if (" + condition + ") active_[" + std::to_string(byte) +
                                         "] |= " + std::to_string(mask) + ";");
            }
            return;
        }

        // P3.3 Generalized Fast-Only Producer-Owned 64-bit PullLine with Read-Before-Clear!
        std::map<std::size_t, std::size_t> sources;
        std::vector<std::size_t> uses(activity.valueFallbacks.size());
        for (std::size_t index = 0; index < activity.values.size(); ++index) {
            const auto row = activity.values[index].fallback;
            if (row == partition::noNode) continue;
            const auto& table = activity.valueFallbacks[row];
            if (table.backward) continue;
            const auto producer = schedule.boundaries[index].producer;
            const auto slot = producer == partition::noNode ? partition::noNode : activity.slots[producer];
            const auto task = slot == partition::noNode || std::ranges::binary_search(
                table.words, slot / activityWordBits, {}, &ActivityPlan::WordMask::word) ? partition::noNode : owner[slot];
            ++uses[row];
            const auto [it, inserted] = sources.try_emplace(row, task);
            if (!inserted && it->second != task) it->second = partition::noNode;
        }
        std::erase_if(sources, [&](const auto& item) { return item.second == partition::noNode; });

        const bool hasDinicPulls = activity.hotPlan && !activity.hotPlan->pullFallbackRows.empty();
        // Group eligible rows by producer task, verifying strict directed fastReachability & cross-CCD fanout.
        struct RouteTargets {
            std::size_t row = 0;
            std::size_t producer = 0;
            std::size_t wordCount = 0;
            std::map<std::pair<std::size_t, std::size_t>, unsigned> targets;
        };
        std::vector<RouteTargets> selected;
        for (const auto& [row, producer] : sources) {
            const auto& words = activity.valueFallbacks[row].words;
            const bool dinicSelected = hasDinicPulls && activity.hotPlan->pullFallbackRows.contains(row);
            if (!dinicSelected && (words.size() < 16 || words.size() > 256)) continue;
            std::map<std::pair<std::size_t, std::size_t>, unsigned> targets;
            std::uint64_t remoteCcdMask = 0;
            bool allReachable = true;
            const auto pCcd = taskCcd[producer];
            for (const auto& rawWord : words) {
                const auto word = activity.effectiveWordMask(rawWord);
                for (auto bits = word.mask; bits; bits &= bits - 1) {
                    const auto slot = word.word * activityWordBits + std::countr_zero(bits);
                    const auto cTask = owner.at(slot);
                    if (cTask != producer) {
                        if (!isReach(producer, cTask)) {
                            allReachable = false;
                            break;
                        }
                        if (taskCcd[cTask] != pCcd) remoteCcdMask |= UINT64_C(1) << taskCcd[cTask];
                    }
                    targets[{cTask, activity.byteIndex(slot)}] |= 1U << (slot % 8);
                }
                if (!allReachable) break;
            }
            if (!allReachable || targets.empty()) continue;
            const auto remoteCcds = std::popcount(remoteCcdMask);
            if (!dinicSelected && (remoteCcds < 3 || targets.size() < 16)) continue;
            if (dinicSelected && remoteCcds == 0) continue;
            selected.push_back({row, producer, words.size(), std::move(targets)});
        }
        if (selected.empty()) return;

        // Allocate producer-owned 64B PullLines (512 route bits per cache line, 1 writer MTask per line!).
        std::map<std::size_t, std::size_t> prodNextBit;
        std::map<std::pair<std::size_t, std::size_t>, std::size_t> prodLineIdx; // (producer, localLine) -> globalLine
        std::size_t totalLines = 0;
        // consumerTask -> (globalLine, wordInLine) -> (byte, dstMask) -> srcBitMask
        std::map<std::size_t, std::map<std::pair<std::size_t, std::size_t>,
                 std::map<std::pair<std::size_t, unsigned>, std::uint64_t>>> consumerSubs;
        std::map<std::size_t, std::set<std::pair<std::size_t, std::size_t>>> producerOwnedWords;

        entry.resize(taskCount);
        usesPullLines = true;
        std::string dispatch;
        for (const auto& rt : selected) {
            const auto bitIdx = prodNextBit[rt.producer]++;
            const auto localLine = bitIdx / 512;
            const auto wordInLine = (bitIdx % 512) / 64;
            const auto bitInWord = bitIdx % 64;
            auto [itLine, ins] = prodLineIdx.try_emplace({rt.producer, localLine}, totalLines);
            if (ins) ++totalLines;
            const auto gLine = itLine->second;
            producerOwnedWords[rt.producer].insert({gLine, wordInLine});
            const std::uint64_t bitMask = UINT64_C(1) << bitInWord;

            dispatch += "case " + std::to_string(rt.row) + ":\n";
            dispatch += "    if (last != " + std::to_string(rt.wordCount) + ") break;\n";
            dispatch += "    grh_pull_lines_[" + std::to_string(gLine) + "].words[" +
                        std::to_string(wordInLine) + "] |= " + std::to_string(bitMask) + "ULL;\n";
            for (const auto& [target, mask] : rt.targets) {
                const auto [cTask, byte] = target;
                if (cTask == rt.producer) {
                    dispatch += "    grh_runtime::Sync<false>::orByte(active_[" + std::to_string(byte) +
                                "], " + std::to_string(mask) + "U);\n";
                    continue;
                }
                consumerSubs[cTask][{gLine, wordInLine}][{byte, mask}] |= bitMask;
            }
            dispatch += "    return;\n";
        }

        // Producer entry: read-before-clear keeps quiet lines in MESI-S (0 S->M RFOs!).
        for (const auto& [prod, owned] : producerOwnedWords) {
            for (const auto& [gLine, w] : owned) {
                const auto ref = "grh_pull_lines_[" + std::to_string(gLine) + "].words[" + std::to_string(w) + "]";
                entry[prod].emplace_back("if (" + ref + ") " + ref + " = 0ULL;");
            }
        }
        // Consumer entry: merge identical single-destination checks across producers AND
        // group multi-destination routes under one cold branch per (producerLine, wordInLine).
        for (const auto& [cTask, wordMap] : consumerSubs) {
            std::map<std::vector<std::pair<std::size_t, unsigned>>, std::vector<std::string>> mergedSinglePreds;
            for (const auto& [lw, dstMap] : wordMap) {
                const auto [gLine, w] = lw;
                std::uint64_t allMask = 0;
                for (const auto& [_, srcMask] : dstMap) allMask |= srcMask;
                std::map<std::uint64_t, std::vector<std::pair<std::size_t, unsigned>>> bySrc;
                for (const auto& [dst, srcMask] : dstMap) bySrc[srcMask].push_back(dst);
                if (bySrc.size() == 1) {
                    const auto& [srcMask, dsts] = *bySrc.begin();
                    mergedSinglePreds[dsts].push_back("(grh_pull_lines_[" + std::to_string(gLine) +
                        "].words[" + std::to_string(w) + "] & " + std::to_string(srcMask) + "ULL)");
                    continue;
                }
                const std::string var = "grh_pl_" + std::to_string(gLine) + "_" + std::to_string(w);
                std::string block = "if (const auto " + var + " = grh_pull_lines_[" + std::to_string(gLine) +
                                    "].words[" + std::to_string(w) + "] & " + std::to_string(allMask) +
                                    "ULL; __builtin_expect(" + var + " != 0ULL, 0)) {\n";
                for (const auto& [srcMask, dsts] : bySrc) {
                    const bool needInner = (srcMask != allMask);
                    if (needInner) block += "    if (" + var + " & " + std::to_string(srcMask) + "ULL) {\n";
                    std::string inner;
                    for (const auto& [byte, dstMask] : dsts) {
                        inner += "grh_runtime::Sync<false>::orByte(active_[" + std::to_string(byte) +
                                 "], " + std::to_string(dstMask) + "U);\n";
                    }
                    coalesceRouteOrRunsInText(inner, activity);
                    block += inner;
                    if (needInner) block += "    }\n";
                }
                block += "}";
                entry[cTask].emplace_back(std::move(block));
            }
            for (const auto& [dsts, terms] : mergedSinglePreds) {
                std::string cond;
                for (std::size_t i = 0; i < terms.size(); ++i) {
                    if (i) cond += " | ";
                    cond += terms[i];
                }
                std::string inner;
                for (const auto& [byte, dstMask] : dsts) {
                    inner += "grh_runtime::Sync<false>::orByte(active_[" + std::to_string(byte) +
                             "], " + std::to_string(dstMask) + "U);\n";
                }
                coalesceRouteOrRunsInText(inner, activity);
                entry[cTask].emplace_back("if (__builtin_expect((" + cond + ") != 0ULL, 0)) {\n" + inner + "}");
            }
        }

        model.privateMembers.emplace_back(
            "struct alignas(64) PullLine { std::array<std::uint64_t, 8> words{}; };\n"
            "std::array<PullLine, " + std::to_string(totalLines) + "> grh_pull_lines_{};");
        model.privateMembers.emplace_back("bool grh_pull_ = false;");
        if (const auto init = std::ranges::find(model.functions, "init", &ModelFunction::name);
            init != model.functions.end()) {
            init->statements.insert(init->statements.begin(), "grh_pull_lines_.fill({});");
        }
        publish->statements.insert(publish->statements.begin(),
            "if (grh_pull_ && first == 0) switch (value) {\n" + dispatch + "}");
    }
};

std::size_t countEffectiveNbaStates(const Shape& shape)
{
    std::vector<bool> banked(shape.nba.size(), false);
    for (const auto& row : shape.bank)
        if (row.state < banked.size()) banked[row.state] = true;
    std::size_t count = 0;
    for (std::size_t i = 0; i < shape.nba.size(); ++i)
        if (!banked[i] && !shape.nba[i].empty()) ++count;
    return count;
}

std::size_t resolveNbaLaneCount(const Skeleton& model, const Shape& shape)
{
    if (model.simThreads <= 8) return model.simThreads;
    const auto mode = resolveCommitPlacementMode();
    if (mode == CommitPlacementMode::CompactCcd0)
        return std::min<std::size_t>(model.simThreads, 8);
    if (mode == CommitPlacementMode::DistributedOwner)
        return model.simThreads;
    const auto nonEmpty = countEffectiveNbaStates(shape);
    if (nonEmpty >= 16 * model.simThreads) return model.simThreads;
    return std::min<std::size_t>(model.simThreads, 8);
}

std::size_t resolveParallelNbaMinStates()
{
    if (const char* s = core::generationOption("parallel-nba-min-states"); s && *s) {
        char* end = nullptr;
        const auto v = std::strtoull(s, &end, 10);
        if (end && !*end) return static_cast<std::size_t>(v);
    }
    return 256;
}

bool isSparseCommitActive(const Skeleton& model, const Shape& shape)
{
    return model.parallelNba && shape.sparseCommit && shape.sparseCommit->enabled &&
           !shape.sparseCommit->entries.empty() && !model.deferNegedge && !model.stateCut &&
           model.cacheGroups > 1 && resolveCommitPlacementMode() != CommitPlacementMode::Serial;
}

bool hasHierLocalNba(const Skeleton& model, const Shape& shape)
{
    if (!model.hierStateCut || model.deferNegedge || !shape.activity.eventTwoLayer ||
        model.dynamicCounts || shape.activity.perfCounters || model.sampleState || !model.nbaAllRegisters)
        return false;
    if (!shape.bank.empty()) return true;
    return std::ranges::any_of(shape.nba, [](const auto& row) { return !row.empty(); });
}

enum class LegacyNbaMode : std::uint8_t { Compact, Root, Auto };
LegacyNbaMode resolveLegacyNbaMode()
{
    if (const char* s = core::generationOption("legacy-nba-mode"); s && *s) {
        const std::string_view sv(s);
        if (sv == "root") return LegacyNbaMode::Root;
        if (sv == "auto") return LegacyNbaMode::Auto;
        if (sv == "compact") return LegacyNbaMode::Compact;
    }
    return LegacyNbaMode::Auto;
}

// P-RouteCoalesce: merge consecutive non-atomic byte-unpacking ORs of the same
// 64-bit expression (e.g. grh_active_mask_*) into single wide orRun<2|4|8> calls.
void coalesceRouteOrRunsInText(std::string& text, const ActivityPlan& activity)
{
    constexpr std::string_view prefix = "grh_runtime::Sync<false>::orByte(";
    if (text.find(prefix) == std::string::npos) return;

    enum class Kind { None, ShiftExpr, ConstByte, ChangeBit };
    struct ParsedLine {
        std::string_view raw;
        Kind kind = Kind::None;
        std::string_view indent;
        std::string_view array;
        std::size_t index = 0;
        std::string_view expr;
        std::size_t shift = 0;
        std::uint8_t mask = 0;
    };
    const auto parseLine = [&](std::string_view line) -> ParsedLine {
        ParsedLine out{line};
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string_view::npos) return out;
        out.indent = line.substr(0, first);
        auto sv = line.substr(first);
        if (!sv.starts_with(prefix)) return out;
        sv.remove_prefix(prefix.size());
        if (sv.starts_with("grh_incoming_[")) {
            out.array = "grh_incoming_";
            sv.remove_prefix(std::string_view("grh_incoming_[").size());
        } else if (sv.starts_with("active_[")) {
            out.array = "active_";
            sv.remove_prefix(std::string_view("active_[").size());
        } else {
            return out;
        }
        ByteLine cur{sv};
        if (!cur.number(out.index) || !cur.take("], ")) return out;
        sv = cur.rest;
        // Pattern 1: static_cast<std::uint8_t>((EXPR) >> SHIFT));
        constexpr std::string_view shiftPfx = "static_cast<std::uint8_t>((";
        if (sv.starts_with(shiftPfx)) {
            auto inner = sv.substr(shiftPfx.size());
            constexpr std::string_view mid = ") >> ";
            const auto midPos = inner.rfind(mid);
            if (midPos != std::string_view::npos) {
                ByteLine shiftCur{inner.substr(midPos + mid.size())};
                if (shiftCur.number(out.shift) && shiftCur.rest == "));" &&
                    (out.shift & 7U) == 0 && out.shift <= 56) {
                    out.expr = inner.substr(0, midPos);
                    out.kind = Kind::ShiftExpr;
                    return out;
                }
            }
        }
        // Pattern 2: static_cast<std::uint8_t>(-CHANGE) & MASKU);
        constexpr std::string_view chgPfx = "static_cast<std::uint8_t>(-";
        if (sv.starts_with(chgPfx)) {
            auto inner = sv.substr(chgPfx.size());
            constexpr std::string_view chgMid = ") & ";
            const auto midPos = inner.find(chgMid);
            if (midPos != std::string_view::npos) {
                ByteLine mCur{inner.substr(midPos + chgMid.size())};
                std::size_t mv = 0;
                if (mCur.number(mv) && mCur.rest == "U);" && mv > 0 && mv <= 255) {
                    out.expr = inner.substr(0, midPos);
                    out.mask = static_cast<std::uint8_t>(mv);
                    out.kind = Kind::ChangeBit;
                    return out;
                }
            }
        }
        // Pattern 3: constant byte MASKU);
        ByteLine cCur{sv};
        std::size_t cv = 0;
        if (cCur.number(cv) && cCur.rest == "U);" && cv > 0 && cv <= 255) {
            out.mask = static_cast<std::uint8_t>(cv);
            out.kind = Kind::ConstByte;
            return out;
        }
        return out;
    };
    const auto contiguous = [&](std::string_view array, std::size_t prevIdx, std::size_t nextIdx) -> bool {
        if (nextIdx != prevIdx + 1) return false;
        if (array == "grh_incoming_") return true;
        if (activity.taskBytes.empty()) return true;
        return nextIdx < activity.taskBytes.size() &&
               activity.taskBytes[nextIdx].offset == activity.taskBytes[prevIdx].offset + 1;
    };

    std::vector<ParsedLine> lines;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const auto nl = text.find('\n', pos);
        const auto end = (nl == std::string::npos) ? text.size() : nl;
        lines.push_back(parseLine(std::string_view(text).substr(pos, end - pos)));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    bool changed = false;
    std::string rebuilt;
    rebuilt.reserve(text.size());
    for (std::size_t i = 0; i < lines.size();) {
        if (i) rebuilt.push_back('\n');
        if (lines[i].kind == Kind::None) {
            rebuilt.append(lines[i].raw);
            ++i;
            continue;
        }
        std::size_t runEnd = i + 1;
        while (runEnd < lines.size() && lines[runEnd].kind == lines[i].kind &&
               lines[runEnd].indent == lines[i].indent &&
               lines[runEnd].array == lines[i].array &&
               lines[runEnd].expr == lines[i].expr &&
               (lines[i].kind != Kind::ShiftExpr || lines[runEnd].shift == lines[runEnd - 1].shift + 8) &&
               contiguous(lines[i].array, lines[runEnd - 1].index, lines[runEnd].index)) {
            ++runEnd;
        }
        const std::size_t runLen = runEnd - i;
        if (runLen < 2) {
            rebuilt.append(lines[i].raw);
            ++i;
            continue;
        }
        changed = true;
        std::size_t k = i;
        bool firstOut = true;
        while (k < runEnd) {
            if (!firstOut) rebuilt.push_back('\n');
            firstOut = false;
            const std::size_t rem = runEnd - k;
            const std::size_t chunk = rem >= 8 ? 8 : (rem >= 4 ? 4 : (rem >= 2 ? 2 : 1));
            if (chunk == 1) {
                rebuilt.append(lines[k].raw);
                ++k;
                continue;
            }
            rebuilt.append(lines[k].indent);
            rebuilt += "grh_runtime::Sync<false>::orRun<";
            rebuilt += std::to_string(chunk);
            rebuilt += ">(&";
            rebuilt.append(lines[k].array);
            rebuilt += "[";
            rebuilt += std::to_string(lines[k].index);
            rebuilt += "], ";
            if (lines[k].kind == Kind::ShiftExpr) {
                if (lines[k].shift == 0) {
                    rebuilt += "(";
                    rebuilt.append(lines[k].expr);
                    rebuilt += ")";
                } else {
                    rebuilt += "((";
                    rebuilt.append(lines[k].expr);
                    rebuilt += ") >> ";
                    rebuilt += std::to_string(lines[k].shift);
                    rebuilt += ")";
                }
            } else {
                std::uint64_t packed = 0;
                for (std::size_t c = 0; c < chunk; ++c)
                    packed |= static_cast<std::uint64_t>(lines[k + c].mask) << (8 * c);
                if (lines[k].kind == Kind::ConstByte) {
                    rebuilt += wordMask(packed);
                } else {
                    rebuilt += "(-static_cast<std::uint64_t>(";
                    rebuilt.append(lines[k].expr);
                    rebuilt += ") & " + wordMask(packed) + ")";
                }
            }
            rebuilt += ");";
            k += chunk;
        }
        i = runEnd;
    }
    if (changed) text = std::move(rebuilt);
}

void coalesceRouteOrRuns(std::vector<Code>& bodies, std::vector<std::vector<ModelFunction>>& helpers,
                         const ActivityPlan& activity)
{
    if (const char* s = core::generationOption("route-coalesce"); s && std::string_view(s) == "0")
        return;
    for (auto& code : bodies)
        for (auto& st : code) coalesceRouteOrRunsInText(st.code, activity);
    for (auto& group : helpers)
        for (auto& fn : group)
            for (auto& st : fn.statements) coalesceRouteOrRunsInText(st.code, activity);
}

struct DormantTask {
    std::string guard;
    std::vector<std::vector<std::size_t>> predecessors;

    void plan(const core::Graph& graph, const partition::Schedule& schedule, const Shape& shape,
              const std::vector<bool>& keep, partition::MTaskOrder& order)
    {
        auto selected = partition::noNode;
        for (const auto& [node, cut] : shape.activity.stickyEnable) {
            if (cut.size() != 1 || shape.nodeSegments[node].taskEnableBoundary != cut.front()) continue;
            if (selected != partition::noNode) {
                const auto size = schedule.nodes[node].members.size();
                const auto best = schedule.nodes[selected].members.size();
                if (size < best || (size == best && node > selected)) continue;
            }
            selected = node;
        }
        if (selected == partition::noNode) return;
        const auto boundary = *shape.nodeSegments[selected].taskEnableBoundary;
        const auto enable = schedule.boundaries[boundary].value;
        std::unordered_map<std::size_t, std::size_t> locations;
        locations.reserve(schedule.boundaries.size());
        for (std::size_t index = 0; index < schedule.boundaries.size(); ++index)
            locations.emplace(schedule.boundaries[index].value.index, index);
        std::vector<core::ValueId> pending{enable};
        std::unordered_set<std::size_t> seen;
        while (!pending.empty()) {
            const auto value = pending.back();
            pending.pop_back();
            if (!seen.insert(value.index).second || !simplify::nativeScalar(graph, value) ||
                graph.valueWidth(value) != 1) continue;
            if (value != enable) {
                if (const auto pos = locations.find(value.index); pos != locations.end()) {
                    const auto index = pos->second;
                    if (schedule.boundaries[index].producer == partition::noNode &&
                        !shape.boundarySlots[index].empty() &&
                        std::ranges::any_of(graph.inputPorts(), [&](const auto& port) { return port.value == value; })) {
                        guard = shape.boundarySlots[index] + " == 0 && " + shape.boundarySlots[boundary] + " == 0";
                        break;
                    }
                    continue;
                }
            }
            const auto op = graph.valueDef(value);
            if (!op) continue;
            const auto kind = graph.opKind(op);
            if (kind != dialect::grh::op::bitAnd && kind != dialect::grh::op::logicAnd &&
                kind != dialect::grh::op::assign) continue;
            for (auto arg : graph.opOperands(op)) pending.push_back(arg);
        }
        if (guard.empty()) return;
        predecessors = partition::projectMTaskPredecessors(graph, schedule, keep, selected);
        order.include(predecessors, keep);
    }
};

void emitEventDispatch(const core::Graph& graph, Skeleton& model, std::vector<ThreadSequence>& sequences,
                       const partition::Schedule& schedule, const std::map<std::string_view, std::size_t>& uses,
                       const Shape& shape, bool trackTopActive, const PublicationPlanes& planes,
                       const DormantTask& dormant, const WakeHintPlan* wakeHints = nullptr,
                       const std::unordered_map<std::uint32_t, std::uint64_t>* pullByteCcds = nullptr)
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
            const auto b = shape.activity.byteIndex(slot);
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
    const auto emitSequence = [&](const std::string& name, Mode mode, ThreadSequence calls,
                                  const Code& epilogue = {}) {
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
            if (mode == Mode::Fast) dispatch.wakeHints = wakeHints;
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
                if (!epilogue.empty()) {
                    const auto pos = (!body.empty() && body.back().code.starts_with("return "))
                        ? body.end() - 1 : body.end();
                    body.insert(pos, epilogue.begin(), epilogue.end());
                }
                addFunction(model.functions, "bool", name, "", std::move(body));
                return;
            }
            const auto child = name + "_" + std::to_string(chunk++);
            addFunction(model.functions, "[[gnu::noinline]] bool", child, "", std::move(body));
            parent.emplace_back("again |= " + child + "();");
        } while (i < calls.size());
        if (!epilogue.empty())
            parent.insert(parent.end(), epilogue.begin(), epilogue.end());
        parent.emplace_back("return again;");
        addFunction(model.functions, "bool", name, "", std::move(parent));
    };
    const auto emit = [&](const std::string& name, Mode mode) {
        if (sequences.size() == 1) return emitSequence(name, mode, sequences.front());

        if (model.hierStateCut) {
            const auto& cut = *schedule.stateCut;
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
            const auto count = static_cast<std::size_t>(std::ranges::count(keep, true));
            if (!count) {
                addFunction(model.functions, "bool", name, "", {"return false;"});
                return;
            }
            const auto lanesPerIsland = std::max<std::uint32_t>(1U, cut.lanesPerIsland);
            for (const auto& task : tasks) {
                const auto id = task.id;
                if (!keep[id]) continue;
                const auto first = model.functions.size();
                emitSequence(name + "_task_" + std::to_string(id), mode, batches[id]);
                const bool coldModeTask = wakeHints && wakeHints->enabled &&
                    (mode == Mode::Top || mode == Mode::Sparse || (mode == Mode::Slow && !dominant.empty()));
                for (auto i = first; i < model.functions.size(); ++i) {
                    if (coldModeTask) {
                        model.functions[i].cold = true;
                        model.functions[i].cacheGroup = 0;
                    } else {
                        model.functions[i].cacheGroup = 1 + static_cast<std::size_t>(cut.physicalCcdOfLane(task.thread));
                    }
                }
                planes.prependDrain(model.functions.back().statements, id, model.cacheGroups > 1);
            }
            Code body;
            const bool quiescentLocalNba = hasHierLocalNba(model, shape) &&
                partition::isQuiescentLocalNbaActive(schedule) && mode != Mode::Top;
            if ((mode == Mode::Top || mode == Mode::Sparse) && count <= 128) {
                std::vector<uint8_t> keptLane(shape.activity.transfers->workers.size(), 0);
                std::uint64_t keptCcdsMask = 0;
                if (model.simThreads > 1) body.emplace_back("mt_pool_.quiesceHierFast();");
                body.emplace_back("bool again = false;");
                for (const auto& task : tasks) {
                    if (keep[task.id]) {
                        if (task.thread < keptLane.size()) keptLane[task.thread] = 1;
                        keptCcdsMask |= (UINT64_C(1) << cut.physicalCcdOfLane(task.thread));
                        body.emplace_back("again |= " + name + "_task_" + std::to_string(task.id) + "();");
                    }
                }
                if (quiescentLocalNba)
                    body.emplace_back("if (runtime_.hasDeferredExit()) { nba_committed_ = true; return false; }");
                else
                    body.emplace_back("if (runtime_.hasDeferredExit()) return false;");
                body.emplace_back("grh_runtime::SenderMask active_senders{};");
                const auto& workers = shape.activity.transfers->workers;
                for (std::size_t t = 0; t < workers.size(); ++t) {
                    if (!workers[t].states.empty() && keptLane[t])
                        body.emplace_back("again |= p_commit_" + std::to_string(t) + "(active_senders);");
                }
                body.emplace_back("if (active_senders) p_pull_inline(active_senders);");
                body.emplace_back("join_round_flags(" + std::to_string(keptCcdsMask) + "ULL);");
                if (quiescentLocalNba) {
                    body.emplace_back("again |= commit_local_nba_quiescent();");
                    body.emplace_back("nba_committed_ = true;");
                }
                body.emplace_back("return again;");
                addFunction(model.functions, "bool", name, "", std::move(body));
                return;
            }
            const auto plan = name + "_plan_";
            model.privateMembers.emplace_back("grh_runtime::HierStateCutPlan " + plan + ";");
            const auto islandCount = cut.islandCount;
            std::vector<std::uint32_t> localIndex(tasks.size(), UINT32_MAX);
            const bool emitEarlyTickets = core::generationFlag("early-tickets", false);
            const auto taskEarlyTicket = [](const auto& t) -> std::uint16_t {
                if constexpr (requires { t.earlyTicket; }) return t.earlyTicket;
                else return UINT16_MAX;
            };
            for (std::uint32_t c = 0; c < islandCount; ++c) {
                const auto begin = cut.islandTaskBegin[c];
                const auto end = cut.islandTaskEnd[c];
                std::uint32_t nextLocal = 0;
                for (std::uint32_t id = begin; id < end; ++id) {
                    if (keep[id]) localIndex[id] = nextLocal++;
                }
                if (nextLocal == 0) continue;
                const auto cStr = std::to_string(c);
                body.emplace_back("static constexpr std::array<grh_runtime::HierStateCutPlan::Task, " +
                                  std::to_string(nextLocal) + "> tasks_" + cStr + "{{");
                std::size_t edgeCount = 0;
                Code predRows;
                for (std::uint32_t id = begin; id < end; ++id) {
                    if (!keep[id]) continue;
                    const auto& task = tasks[id];
                    std::string row;
                    for (auto p : pred[id]) {
                        if (p < begin || p >= end || localIndex[p] == UINT32_MAX)
                            throw std::logic_error("Cross-island combinational dependency in HierStateCut");
                        if (!row.empty()) row += ", ";
                        row += std::to_string(localIndex[p]);
                        ++edgeCount;
                    }
                    if (!row.empty()) predRows.emplace_back(row + ",");
                    const std::uint32_t localHome = (task.thread % lanesPerIsland) |
                        (task.fixedWorker ? (UINT32_C(1) << 31) : 0U);
                    const std::uint16_t earlyTicket = emitEarlyTickets ? taskEarlyTicket(task) : UINT16_MAX;
                    body.emplace_back("    {[](void* p) { return static_cast<Impl*>(p)->" + name + "_task_" +
                                      std::to_string(id) + "(); }, " + std::to_string(localHome) + "U, " +
                                      std::to_string(edgeCount) + ", " + std::to_string(earlyTicket) + "},");
                }
                body.emplace_back("}};");
                if (edgeCount > 0) {
                    body.emplace_back("static constexpr std::array<std::uint32_t, " +
                                      std::to_string(edgeCount) + "> preds_" + cStr + "{");
                    for (auto& row : predRows) body.push_back(std::move(row));
                    body.emplace_back("};");
                }
            }
            body.emplace_back("const std::array<grh_runtime::HierStateCutPlan::IslandSpec, " +
                              std::to_string(islandCount) + "> islands{{");
            for (std::uint32_t c = 0; c < islandCount; ++c) {
                const auto begin = cut.islandTaskBegin[c];
                const auto end = cut.islandTaskEnd[c];
                std::size_t kCount = 0, eCount = 0;
                for (std::uint32_t id = begin; id < end; ++id) {
                    if (!keep[id]) continue;
                    ++kCount;
                    eCount += pred[id].size();
                }
                const auto cStr = std::to_string(c);
                if (kCount == 0) {
                    body.emplace_back("    {{}, {}},");
                } else if (eCount == 0) {
                    body.emplace_back("    {tasks_" + cStr + ", {}},");
                } else {
                    body.emplace_back("    {tasks_" + cStr + ", preds_" + cStr + "},");
                }
            }
            body.emplace_back("}};");
            if (mode == Mode::Fast && !planes.spans.empty()) {
                for (std::uint32_t c = 0; c < islandCount; ++c) {
                    const auto begin = cut.islandTaskBegin[c];
                    const auto end = cut.islandTaskEnd[c];
                    std::size_t kCount = 0;
                    for (std::uint32_t id = begin; id < end; ++id)
                        if (keep[id]) ++kCount;
                    if (!kCount) continue;
                    const auto cStr = std::to_string(c);
                    body.emplace_back("static constexpr std::array<std::size_t, " + std::to_string(kCount) +
                                      "> sources_" + cStr + "{");
                    for (std::uint32_t id = begin; id < end; ++id) {
                        if (!keep[id]) continue;
                        const auto& span = planes.spans[id];
                        const auto offset = span.width ? std::to_string(planes.offsets[span.begin][0]) :
                                                         "std::numeric_limits<std::size_t>::max()";
                        body.emplace_back("    " + offset + ",");
                    }
                    body.emplace_back("};");
                }
                body.emplace_back("const std::array<std::span<const std::size_t>, " +
                                  std::to_string(islandCount) + "> island_sources{{");
                for (std::uint32_t c = 0; c < islandCount; ++c) {
                    const auto begin = cut.islandTaskBegin[c];
                    const auto end = cut.islandTaskEnd[c];
                    bool hasAny = false;
                    for (std::uint32_t id = begin; id < end; ++id)
                        if (keep[id]) { hasAny = true; break; }
                    body.emplace_back(hasAny ? ("    sources_" + std::to_string(c) + ",") : "    {},");
                }
                body.emplace_back("}};");
                body.emplace_back(plan + ".bindSources(grh_incoming_, island_sources);");
            }
            const bool fuseLocalNba = hasHierLocalNba(model, shape) && !quiescentLocalNba && mode != Mode::Top;
            const char* freezeArg = (mode != Mode::Fast || schedule.mtasks->freezeSchedule) ? "true" : "false";
            const std::string localNbaArg = fuseLocalNba
                ? "[](void* p, std::uint32_t t) { return static_cast<Impl*>(p)->commit_local_nba_lane(t); }"
                : "nullptr";
            const std::uint32_t modeCode =
                mode == Mode::Fast ? 0U : mode == Mode::Slow ? 1U : mode == Mode::Sparse ? 2U : 3U;
            if (const char* dagPath = core::generationOption("emit-warmstart-dag");
                dagPath && dagPath[0] != '\0' && (mode == Mode::Fast || (mode == Mode::Slow && dominant.empty()))) {
                std::ofstream df(dagPath, std::ios::trunc);
                if (!df)
                    throw std::runtime_error(std::string("Failed to open -gen-emit-warmstart-dag: ") + dagPath);
                const auto writeJsonStr = [&](std::string_view s) {
                    df << '"';
                    for (unsigned char ch : s) {
                        if (ch == '"' || ch == '\\') { df << '\\' << static_cast<char>(ch); }
                        else if (ch == '\n') { df << "\\n"; }
                        else if (ch == '\r') { df << "\\r"; }
                        else if (ch == '\t') { df << "\\t"; }
                        else if (ch < 0x20) {
                            char buf[8];
                            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                            df << buf;
                        } else {
                            df << static_cast<char>(ch);
                        }
                    }
                    df << '"';
                };
                df << "{\n  \"schema\": \"grhsim-warmstart-dag-v1\",\n"
                   << "  \"mode\": " << modeCode << ",\n"
                   << "  \"islands\": " << islandCount << ",\n"
                   << "  \"lanes_per_island\": " << lanesPerIsland << ",\n"
                   << "  \"tasks\": [\n";
                bool firstTask = true;
                for (std::uint32_t c = 0; c < islandCount; ++c) {
                    const auto begin = cut.islandTaskBegin[c];
                    const auto end = cut.islandTaskEnd[c];
                    for (std::uint32_t id = begin; id < end; ++id) {
                        if (!keep[id]) continue;
                        const auto& task = tasks[id];
                        std::map<std::string, std::uint64_t> writtenWeight;
                        std::set<std::string> readStates;
                        for (std::size_t slot = task.slotBegin; slot < task.slotBegin + task.slotCount; ++slot) {
                            const auto nodeId = schedule.compute[slot];
                            const auto& members = schedule.nodes[nodeId].members;
                            const std::uint64_t nodeOps = std::max<std::size_t>(1, members.size());
                            std::vector<std::string> nodeWriters;
                            for (const auto op : members) {
                                const auto kind = graph.opKind(op);
                                if (partition::isWrite(kind)) {
                                    const auto decl = partition::stateDeclaration(graph, op);
                                    if (!decl) continue;
                                    const auto sym = graph.symbolText(graph.operationSymbol(decl));
                                    if (!sym.empty()) nodeWriters.emplace_back(sym);
                                } else if (partition::isRead(kind)) {
                                    const auto decl = partition::stateDeclaration(graph, op);
                                    if (!decl) continue;
                                    const auto sym = graph.symbolText(graph.operationSymbol(decl));
                                    if (!sym.empty()) readStates.emplace(sym);
                                }
                            }
                            if (!nodeWriters.empty()) {
                                const std::uint64_t perWriter =
                                    std::max<std::uint64_t>(1, nodeOps / nodeWriters.size());
                                for (const auto& sym : nodeWriters) writtenWeight[sym] += perWriter;
                            }
                        }
                        if (!firstTask) df << ",\n";
                        firstTask = false;
                        df << "    {\"island\": " << c << ", \"task\": " << localIndex[id] << ", \"preds\": [";
                        bool firstPred = true;
                        for (auto p : pred[id]) {
                            if (p < begin || p >= end || localIndex[p] == UINT32_MAX) continue;
                            if (!firstPred) df << ", ";
                            firstPred = false;
                            df << localIndex[p];
                        }
                        df << "], \"written_states\": [";
                        bool firstW = true;
                        for (const auto& [sym, w] : writtenWeight) {
                            (void)w;
                            if (!firstW) df << ", ";
                            firstW = false;
                            writeJsonStr(sym);
                        }
                        df << "], \"written_weights\": [";
                        firstW = true;
                        for (const auto& [sym, w] : writtenWeight) {
                            (void)sym;
                            if (!firstW) df << ", ";
                            firstW = false;
                            df << w;
                        }
                        df << "]";
                        if (writtenWeight.empty() && !readStates.empty()) {
                            df << ", \"read_states\": [";
                            bool firstR = true;
                            for (const auto& sym : readStates) {
                                if (!firstR) df << ", ";
                                firstR = false;
                                writeJsonStr(sym);
                            }
                            df << "]";
                        }
                        df << "}";
                    }
                }
                df << "\n  ]\n}\n";
                if (!df)
                    throw std::runtime_error(std::string("Failed writing -gen-emit-warmstart-dag: ") + dagPath);
            }
            const auto balance = skeleton_detail::resolvePullClBalanceMode();
            const bool crossCcdPullSpill = balance == skeleton_detail::PullClBalanceMode::Cap ||
                                           balance == skeleton_detail::PullClBalanceMode::Global;
            const bool useSumFilter = skeleton_detail::pullSummaryFilterEnabled();
            const bool b1LocalEligible =
                model.hasStateShadows && !crossCcdPullSpill && !useSumFilter && !fuseLocalNba &&
                shape.activity.transfers &&
                shape.activity.transfers->shadowPlan.allRemoteReadsShadowed &&
                shape.activity.transfers->shadowPlan.allExportsHaveAnchor;
            const std::string shadowHooksArg = b1LocalEligible
                ? ", grh_runtime::HierStateCutPlan::ShadowHooks{true, "
                  "[](void* p, std::uint32_t t, grh_runtime::SenderMask m, grh_runtime::ShadowDeferBuf* d) { static_cast<Impl*>(p)->pull_export_lane_defer(t, m, d); }, "
                  "[](void* p, const grh_runtime::ShadowDeferBuf& d) noexcept { static_cast<Impl*>(p)->flush_shadow_defer(d); }, "
                  "[](void* p) noexcept { static_cast<Impl*>(p)->rollback_exports_and_shadows(); }, "
                  "[](void* p) noexcept { static_cast<Impl*>(p)->discard_staged_exports(); }, "
                  "[](void* p, std::uint32_t t, grh_runtime::SenderMask& m, std::uint64_t& d) { return static_cast<Impl*>(p)->commit_export_lane_dst(t, m, d); }, b1PrereqMask.data(), "
                  "[](void* p, grh_runtime::ShadowDeferBuf& d, bool ok) noexcept { static_cast<Impl*>(p)->flush_shadow_batch(d, ok); }, "
                  "[](void* p, std::uint32_t c) noexcept { return static_cast<Impl*>(p)->round_flags_mask_ccd(c); }}"
                : ", grh_runtime::HierStateCutPlan::ShadowHooks{false, nullptr, nullptr, nullptr, "
                  "[](void* p) noexcept { static_cast<Impl*>(p)->discard_staged_exports(); }, nullptr, nullptr, nullptr, nullptr}";
            body.emplace_back((quiescentLocalNba ? "bool grh_again = " : "const bool grh_again = ") + plan +
                              ".run(mt_pool_, runtime_, this, runtime_.evaluationCount(), islands, " +
                              std::string(freezeArg) + ", " + localNbaArg +
                              ", [](void* p, std::uint32_t t, grh_runtime::SenderMask& m) { return static_cast<Impl*>(p)->commit_export_lane(t, m); }" +
                              ", [](void* p, std::uint32_t t, grh_runtime::SenderMask m) { static_cast<Impl*>(p)->pull_export_lane(t, m); }" +
                              ", nullptr" +
                              ", [](void* p, std::uint32_t c) noexcept { return static_cast<Impl*>(p)->round_flags_dirty_ccd(c); }, " +
                              std::to_string(modeCode) + "U" +
                              (useSumFilter
                                  ? ", [](void* p, std::uint32_t t, grh_runtime::SenderMask& m, std::uint64_t& s0) { return static_cast<Impl*>(p)->commit_export_lane_summary(t, m, s0); }"
                                    ", [](void* p, std::uint32_t t, grh_runtime::SenderMask m, const std::uint64_t* sum) { static_cast<Impl*>(p)->pull_export_lane_summary(t, m, sum); }"
                                  : ", nullptr, nullptr") +
                              shadowHooksArg + ");");
            if (fuseLocalNba)
                body.emplace_back("if (!runtime_.hasDeferredExit()) nba_committed_ = true;");
            body.emplace_back("if (const auto grh_rd = " + plan + ".lastRoundDirtyMask()) join_round_flags(grh_rd);");
            if (quiescentLocalNba) {
                if (model.simThreads > 1) {
                    body.emplace_back("if (!runtime_.hasDeferredExit() && !" + plan + ".lastAborted()) {");
                    body.emplace_back("    mt_pool_.quiesceHierFast();");
                    body.emplace_back("    grh_again |= commit_local_nba_quiescent();");
                    body.emplace_back("}");
                } else {
                    body.emplace_back("if (!runtime_.hasDeferredExit() && !" + plan + ".lastAborted())");
                    body.emplace_back("    grh_again |= commit_local_nba_quiescent();");
                }
                body.emplace_back("nba_committed_ = true;");
            }
            body.emplace_back("return grh_again;");
            addFunction(model.functions, "bool", name, "", std::move(body));
            return;
        }
        if (model.stateCut) {
            std::size_t retained = 0;
            std::uint64_t mask = 0;
            const auto boxes = [&](auto s) { return name + "_" + std::to_string(s) + "_boxes"; };
            for (std::size_t s = 0; s < sequences.size(); ++s) {
                const auto count = std::ranges::count_if(sequences[s], [&](const auto& batch) {
                    return mode == Mode::Top ? !batch.topInvocation.empty() : mode != Mode::Sparse || batch.sparse;
                });
                if (!count) continue;
                retained += count;
                mask |= UINT64_C(1) << s;
                const auto first = model.functions.size();
                emitSequence(boxes(s), mode, sequences[s]);
                const bool coldModeBox = wakeHints && wakeHints->enabled &&
                    (mode == Mode::Top || mode == Mode::Sparse || (mode == Mode::Slow && !dominant.empty()));
                for (auto i = first; i < model.functions.size(); ++i) {
                    if (coldModeBox) {
                        model.functions[i].cold = true;
                        model.functions[i].cacheGroup = 0;
                    } else {
                        model.functions[i].cacheGroup = s + 1;
                    }
                }
            }
            if (!retained) {
                addFunction(model.functions, "bool", name, "", {"return false;"});
                return;
            }
            Code body;
            if ((mode == Mode::Top || mode == Mode::Sparse) && retained <= 128) {
                body.emplace_back("bool again = false;");
                for (auto bits = mask; bits; bits &= bits - 1)
                    body.emplace_back("again |= " + boxes(std::countr_zero(bits)) + "();");
                body.emplace_back("if (runtime_.hasDeferredExit()) return false;");
                body.emplace_back("std::uint64_t active_senders = 0;");
                for (auto bits = mask; bits; bits &= bits - 1)
                    body.emplace_back("again |= p_commit_" + std::to_string(std::countr_zero(bits)) +
                                      "(active_senders);");
                body.emplace_back("if (active_senders) p_pull_inline(active_senders);");
            } else {
                const auto plan = name + "_plan_";
                model.privateMembers.emplace_back("grh_runtime::StateCutPlan " + plan + ";");
                body.emplace_back("static constexpr grh_runtime::StateCutPlan::Slice slices[] = {");
                for (std::size_t s = 0; s < sequences.size(); ++s) {
                    const auto id = std::to_string(s);
                    const auto call = (mask >> s) & 1 ?
                        "[](void* p) { return static_cast<Impl*>(p)->" + boxes(s) + "(); }" : "nullptr";
                    body.emplace_back("    {" + call + ",\n"
                        "     [](void* p, std::uint64_t& m) { return static_cast<Impl*>(p)->p_commit_" + id + "(m); },\n"
                        "     [](void* p, std::uint64_t m) { return static_cast<Impl*>(p)->p_pull_" + id + "(m); }},");
                }
                body.emplace_back("};");
                body.emplace_back("bool again = " + plan + ".run(mt_pool_, runtime_, this, slices, " +
                                  (model.cacheGroups > 1 ? "slice_traffic_" : "nullptr") + ");");
            }
            body.emplace_back("join_round_flags(" + std::to_string(mask) + "ULL);");
            body.emplace_back("return again;");
            addFunction(model.functions, "bool", name, "", std::move(body));
            return;
        }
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
        ReaderSignals signals;
        if (mode == Mode::Fast && static_cast<std::size_t>(count) == tasks.size())
            signals.plan(model, schedule, shape.activity, pred);
        if (mode == Mode::Fast && signals.usesPullLines && static_cast<std::size_t>(count) != tasks.size())
            throw std::logic_error("Incomplete Fast pull projection");
        if (!count) {
            addFunction(model.functions, "bool", name, "", {"return false;"});
            return;
        }

        const auto countU = static_cast<std::size_t>(count);
        const bool sparseFastMode = isSparseCommitActive(model, shape) && mode == Mode::Fast &&
                                    countU == tasks.size();
        const auto buildAnchorEpilogue = [&](std::size_t taskId) -> Code {
            if (!sparseFastMode) return {};
            const auto& sc = *shape.sparseCommit;
            if (taskId >= sc.byAnchor.size() || sc.byAnchor[taskId].empty()) return {};
            const auto& idxs = sc.byAnchor[taskId];
            const auto ownerLane = sc.entries[idxs.front()].ownerLane;
            std::set<std::uint32_t> words;
            for (const auto ei : idxs) words.insert(sc.entries[ei].dirtyWord);
            Code ep;
            ep.emplace_back("if (__builtin_expect(commit_state_ == CommitState::Staging, 1)) {");
            const bool needFireCheck = (sc.fireExpr != dominant);
            if (needFireCheck)
                ep.emplace_back("    if (" + sc.fireExpr + " != 0) {");
            ep.emplace_back("    auto& grh_sl = sparse_lane_" + std::to_string(ownerLane) + "_;");
            for (const auto w : words)
                ep.emplace_back("    std::uint64_t grh_sd_" + std::to_string(w) + " = 0ULL;");
            for (const auto ei : idxs)
                ep.emplace_back(sc.entries[ei].stageCode);
            if (words.size() == 1) {
                const auto w = *words.begin();
                ep.emplace_back("    if (grh_sd_" + std::to_string(w) + ") { grh_sl.dirty[" +
                                std::to_string(w) + "] |= grh_sd_" + std::to_string(w) +
                                "; mt_pool_.markLaneCommitDirty(" + std::to_string(ownerLane) + "U); }");
            } else {
                ep.emplace_back("    bool grh_any_sd = false;");
                for (const auto w : words) {
                    ep.emplace_back("    if (grh_sd_" + std::to_string(w) + ") { grh_sl.dirty[" +
                                    std::to_string(w) + "] |= grh_sd_" + std::to_string(w) +
                                    "; grh_any_sd = true; }");
                }
                ep.emplace_back("    if (grh_any_sd) mt_pool_.markLaneCommitDirty(" +
                                std::to_string(ownerLane) + "U);");
            }
            if (needFireCheck) ep.emplace_back("    }");
            ep.emplace_back("}");
            return ep;
        };
        // Each mode numbers its retained tasks densely in the original slot order.
        std::vector<std::size_t> index(tasks.size());
        std::size_t next = 0, edges = 0;
        Code body{"static constexpr std::array<grh_runtime::ComputePlan::Task, " + std::to_string(count) +
                  "> tasks{{"};
        Code rows;
        // Compute DAG depth and active lane count over kept tasks to decide
        // structural parallelism gain G = N - max(D, ceil(N / L)).
        std::vector<std::size_t> dagDepth(tasks.size(), 0);
        std::size_t maxDepth = 0;
        std::vector<bool> laneUsed(model.simThreads, false);
        std::size_t activeLanes = 0;
        std::size_t retainedSlots = 0;
        for (const auto& task : tasks) {
            const auto id = task.id;
            if (!keep[id]) continue;
            index[id] = next++;
            retainedSlots += task.slotCount;
            std::size_t d = 1;
            for (auto p : pred[id]) d = std::max(d, dagDepth[p] + 1);
            dagDepth[id] = d;
            maxDepth = std::max(maxDepth, d);
            if (task.thread < laneUsed.size() && !laneUsed[task.thread]) {
                laneUsed[task.thread] = true;
                ++activeLanes;
            }
            const auto child = name + "_task_" + std::to_string(id);
            const auto first = model.functions.size();
            emitSequence(child, mode, std::move(batches[id]), buildAnchorEpilogue(id));
            const bool coldModeTask = wakeHints && wakeHints->enabled &&
                (mode == Mode::Top || mode == Mode::Sparse || (mode == Mode::Slow && !dominant.empty()));
            if (coldModeTask) {
                for (auto i = first; i < model.functions.size(); ++i) {
                    model.functions[i].cold = true;
                    model.functions[i].cacheGroup = 0;
                }
            } else if (model.cacheGroups > 1) {
                for (auto i = first; i < model.functions.size(); ++i)
                    model.functions[i].cacheGroup = 1 + task.thread / (model.simThreads / model.cacheGroups);
            }
            planes.prependDrain(model.functions.back().statements, id, model.cacheGroups > 1);
            if (!signals.entry.empty()) {
                auto& code = model.functions.back().statements;
                code.insert(code.begin(), signals.entry[id].begin(), signals.entry[id].end());
            }
            std::string row;
            for (auto p : pred[id]) row += std::to_string(index[p]) + ", ";
            if (!row.empty()) {
                row.pop_back();
                rows.emplace_back(std::move(row));
            }
            edges += pred[id].size();
            const bool emitFixedBit = task.fixedWorker && (mode == Mode::Fast || mode == Mode::Slow);
            const auto homeField = emitFixedBit
                ? (static_cast<std::uint32_t>(task.thread) | (UINT32_C(1) << 31))
                : static_cast<std::uint32_t>(task.thread);
            body.emplace_back("    {[](void* p) { return static_cast<Impl*>(p)->" + child + "(); }, " +
                              std::to_string(homeField) + "U, " + std::to_string(edges) + "},");
        }
        body.emplace_back("}};");
        body.emplace_back("static constexpr std::array<std::uint32_t, " + std::to_string(edges) + "> pred{");
        for (auto& row : rows) body.push_back(std::move(row));
        body.emplace_back("};");
        if (!signals.entry.empty()) {
            body.emplace_back("struct ResetPull { bool& active; ~ResetPull() { active = false; } } reset{grh_pull_};");
            body.emplace_back("grh_pull_ = true;");
        }
        const auto effLanes = std::max<std::size_t>(1, activeLanes);
        const auto lowerBound = std::max(maxDepth, (countU + effLanes - 1) / effLanes);
        const auto gain = countU > lowerBound ? countU - lowerBound : 0;
        const bool forceSerialProjected = (model.simThreads <= 8)
            ? (countU <= 128)
            : (countU <= 1 || gain < 2 || (countU <= 128 && retainedSlots < 256));
        if ((mode == Mode::Top || mode == Mode::Sparse) && forceSerialProjected) {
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
            if (model.deferNegedge) {
                // The task table is already in schedule order. The caller
                // drains the falling prefix before publishing a rising edge.
                body.emplace_back("if (deferred_negedge_) {\n"
                                  "    bool again = false;\n"
                                  "    for (const auto& task : tasks) again |= task.call(this);\n"
                                  "    return again;\n}");
            }
            const char* modeArg = (mode == Mode::Top) ? "grh_runtime::ComputePlan::Mode::Top"
                : (mode == Mode::Sparse) ? "grh_runtime::ComputePlan::Mode::Sparse"
                : (mode == Mode::Slow) ? "grh_runtime::ComputePlan::Mode::Slow"
                                       : "grh_runtime::ComputePlan::Mode::Fast";
            const char* freezeArg = (mode == Mode::Fast && schedule.mtasks->freezeSchedule) ? "true" : "false";
            const bool bindDualSources =
                mode == Mode::Fast && model.cacheGroups == 2 && !model.stateCut && !planes.spans.empty();
            if (bindDualSources) {
                body.emplace_back("static constexpr std::array<std::size_t, tasks.size()> sources{");
                for (const auto& task : tasks) {
                    if (!keep[task.id]) continue;
                    const auto& span = planes.spans[task.id];
                    const auto offset = span.width ? std::to_string(planes.offsets[span.begin][0]) :
                                                     "std::numeric_limits<std::size_t>::max()";
                    body.emplace_back("    " + offset + ",");
                }
                body.emplace_back("};");
                body.emplace_back(plan + ".bindSources(grh_incoming_, sources);");
            }
            const bool useFusedNba =
                model.parallelNba && mode != Mode::Top && mode != Mode::Sparse && !isSparseCommitActive(model, shape);
            if (!sparseFastMode && (mode == Mode::Fast || (mode == Mode::Slow && dominant.empty())) &&
                !dormant.guard.empty() && static_cast<std::size_t>(count) == tasks.size() && pred != dormant.predecessors) {
                const auto quiet = name + "_inactive_plan_";
                model.privateMembers.emplace_back("grh_runtime::ComputePlan " + quiet + ";");
                body.emplace_back("if (" + dormant.guard + ") {");
                body.emplace_back("    static const auto adjusted = [] {");
                body.emplace_back("        auto copy = tasks;");
                body.emplace_back("        constexpr std::uint32_t ends[] = {");
                std::size_t total = 0;
                for (const auto& row : dormant.predecessors) {
                    total += row.size();
                    body.emplace_back("            " + std::to_string(total) + ",");
                }
                body.emplace_back("        };");
                body.emplace_back("        for (std::size_t index = 0; index < copy.size(); ++index) copy[index].end = ends[index];");
                body.emplace_back("        return copy;");
                body.emplace_back("    }();");
                body.emplace_back("    static constexpr std::array<std::uint32_t, " + std::to_string(total) + "> reduced{");
                for (const auto& row : dormant.predecessors) {
                    std::string line;
                    for (auto parent : row) line += std::to_string(parent) + ", ";
                    if (line.empty()) continue;
                    line.pop_back();
                    body.emplace_back("        " + line);
                }
                body.emplace_back("    };");
                if (bindDualSources)
                    body.emplace_back("    " + quiet + ".bindSources(grh_incoming_, sources);");
                if (useFusedNba) {
                    const auto nbaLanes = resolveNbaLaneCount(model, shape);
                    body.emplace_back("    return " + quiet + ".runFused(mt_pool_, this, runtime_.evaluationCount(), adjusted, reduced, " +
                                      std::string(modeArg) + ", " + freezeArg +
                                      ", [](void* p, std::uint32_t t) { return static_cast<Impl*>(p)->commit_lane(t); }" +
                                      ", mt_pool_.ccdMaskForThreads(" + std::to_string(nbaLanes) + ")" +
                                      ", [](void* p) { return static_cast<Impl*>(p)->should_commit(); });");
                } else {
                    body.emplace_back("    return " + quiet + ".run(mt_pool_, this, runtime_.evaluationCount(), adjusted, reduced, " +
                                      std::string(modeArg) + ", " + freezeArg + ");");
                }
                body.emplace_back("}");
            }
            if (sparseFastMode) {
                body.emplace_back("const bool grh_stage = !runtime_.hasDeferredTasks() && " + plan +
                                  ".sparseCommitReady(mt_pool_, " + std::string(modeArg) + ", " + freezeArg + ");");
                body.emplace_back("if (grh_stage) commit_state_ = CommitState::Staging;");
                body.emplace_back("try {");
                body.emplace_back("    const bool grh_again = " + plan +
                                  ".runFused(mt_pool_, this, runtime_.evaluationCount(), tasks, pred, " +
                                  std::string(modeArg) + ", " + freezeArg +
                                  ", [](void* p, std::uint32_t t) { return static_cast<Impl*>(p)->commit_lane(t); }" +
                                  ", 0ULL, nullptr" +
                                  ", [](void* p, std::uint64_t dirtyMask) { return static_cast<Impl*>(p)->decide_commit(dirtyMask); });");
                body.emplace_back("    if (commit_state_ == CommitState::Staged) { commit_state_ = CommitState::Complete; nba_committed_ = true; }");
                body.emplace_back("    else if (commit_state_ == CommitState::Staging) { discard_sparse_commit(); }");
                body.emplace_back("    return grh_again;");
                body.emplace_back("} catch (...) {");
                body.emplace_back("    discard_sparse_commit();");
                body.emplace_back("    throw;");
                body.emplace_back("}");
            } else if (useFusedNba) {
                const auto nbaLanes = resolveNbaLaneCount(model, shape);
                body.emplace_back("return " + plan + ".runFused(mt_pool_, this, runtime_.evaluationCount(), tasks, pred, " +
                                  std::string(modeArg) + ", " + freezeArg +
                                  ", [](void* p, std::uint32_t t) { return static_cast<Impl*>(p)->commit_lane(t); }" +
                                  ", mt_pool_.ccdMaskForThreads(" + std::to_string(nbaLanes) + ")" +
                                  ", [](void* p) { return static_cast<Impl*>(p)->should_commit(); });");
            } else {
                body.emplace_back("return " + plan + ".run(mt_pool_, this, runtime_.evaluationCount(), tasks, pred, " +
                                  std::string(modeArg) + ", " + freezeArg + ");");
            }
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
                fn.statements.insert(fn.statements.begin(), "if (!may_have_top_active_) return false;");
            } else if (sparseGateMasks.size() <= 32) {
                Code guard{"if (!may_have_top_active_) {", "    bool grh_sparse_ready = false;"};
                for (const auto& [gate, bytes] : sparseGateMasks) {
                    std::string check;
                    std::uint64_t gatePullCcds = 0ULL;
                    for (const auto& [b, m] : bytes) {
                        if (!check.empty()) check += " | ";
                        check += "(" + planes.load(b) + " & " + std::to_string(m) + "U)";
                        if (model.hierStateCut && model.simThreads > 1 && pullByteCcds) {
                            const std::uint32_t physByte = shape.activity.taskBytes.empty()
                                ? static_cast<std::uint32_t>(b)
                                : static_cast<std::uint32_t>(shape.activity.taskBytes[b].offset);
                            if (const auto it = pullByteCcds->find(physByte); it != pullByteCcds->end())
                                gatePullCcds |= it->second;
                        }
                    }
                    if (gatePullCcds != 0ULL) {
                        guard.emplace_back("    if (!grh_sparse_ready && (" + std::string(gate) + ")) { "
                                           "mt_pool_.waitHierFastCcds(" + std::to_string(gatePullCcds) + "ULL); "
                                           "if ((" + check + ") != 0) grh_sparse_ready = true; }");
                    } else {
                        guard.emplace_back("    if (!grh_sparse_ready && (" + std::string(gate) + ") && ((" +
                                           check + ") != 0)) grh_sparse_ready = true;");
                    }
                }
                guard.emplace_back("    if (!grh_sparse_ready) return false;");
                guard.emplace_back("}");
                if (model.hierStateCut && model.simThreads > 1) guard.emplace_back("mt_pool_.quiesceHierFast();");
                if (!model.stateCut) guard.emplace_back("may_have_top_active_ = true;");
                fn.statements.insert(fn.statements.begin(), guard.begin(), guard.end());
            } else if (!model.stateCut) {
                fn.statements.insert(fn.statements.begin(), "may_have_top_active_ = true;");
            }
        } else if (!model.stateCut) {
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
            if (bodies[i].key.empty() || bodies[i].usesPending || bodies[i].segmented ||
                bodies[i].key.find("grh_decode_selected_") != std::string::npos) return false;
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

std::string writeRangeMask(const auto& guards, std::span<const partition::NodeId> nodes)
{
    if (nodes.empty() || nodes.size() > 64) return {};
    std::string mask, longRuns, other;
    std::size_t terms = 0;
    std::uint64_t passthrough = 0;
    for (std::size_t begin = 0; begin < nodes.size();) {
        const auto first = guards.find(nodes[begin]);
        if (first == guards.end()) return {};
        const auto& guard = first->second;
        if (guard.index.empty() || guard.first >= guard.end) return {};
        if (!begin) other = guard.other;
        if (guard.other != other) return {};
        const auto stride = guard.end - guard.first;
        auto limit = guard.end;
        auto end = begin + 1;
        while (end < nodes.size()) {
            const auto next = guards.find(nodes[end]);
            if (next == guards.end()) return {};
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

std::string sharedStickyCut(const Shape& shape, std::span<const partition::NodeId> run)
{
    const auto& enables = shape.activity.stickyEnable;
    const auto& cut = enables.at(run.front());
    if (!std::ranges::all_of(run, [&](auto n) { return enables.at(n) == cut; })) return {};
    std::string keep;
    for (auto boundary : cut) {
        if (!keep.empty()) keep += " | ";
        keep += shape_detail::condition(shape.boundarySlots.at(boundary));
    }
    return keep;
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
    const bool sticky = shape.stickyWrites.contains(nodes.front());
    const auto& guards = sticky ? shape.stickyWrites : shape.privateWrites;
    if (const auto first = guards.find(nodes.front());
        first != guards.end() && !first->second.index.empty()) {
        for (std::size_t offset = 0; offset < count; offset += 8) {
            const auto bytes = std::min<std::size_t>(8, count - offset);
            const auto index = std::to_string(begin + offset);
            const auto row = std::to_string(call.row + offset * 8);
            const auto run = nodes.subspan(offset * 8, bytes * 8);
            const auto mask = writeRangeMask(guards, run);
            if (mask.empty()) {
                result += chunk(bytes, index, row);
                continue;
            }
            // Preserve every live bit while the common cut is true, even if
            // no write range hits. A shared cut cannot change inside the run.
            std::string keep;
            if (sticky) {
                keep = sharedStickyCut(shape, run);
                if (keep.empty()) {
                    result += chunk(bytes, index, row);
                    continue;
                }
                result += "{\nconst bool grh_rearm = " + keep + ";\n";
            }
            result += "if (const auto grh_live = takeByteActivity<" + std::to_string(bytes) + ">(" + index +
                      (sticky ? ", grh_rearm); grh_live && grh_rearm" : ")") +
                      ") {\n    if (const auto grh_bits = grh_live & (" + mask + "))\n"
                      "        compute_shared_mask_" + id + "(grh_bits, kSharedParams_" + id + " + " + row +
                      (call.usesAgain ? ", again);\n}\n" : ");\n}\n");
            if (sticky) result += "}\n";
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
    const auto wakeHints = WakeHintPlan::make(shape, schedule, options.dynamicCounts, model.sampleState, provenance);
    std::vector<Code> bodies(schedule.compute.size());
    std::vector<SharedBody> candidates(share ? bodies.size() : 0);
    std::vector<std::size_t> slotGroup;
    if (model.stateCut || model.cacheGroups > 1) {
        slotGroup.resize(schedule.compute.size());
        const auto ccdSize = std::max<std::size_t>(1, model.simThreads / std::max<std::size_t>(1, model.cacheGroups));
        for (const auto& task : schedule.mtasks->tasks)
            std::fill_n(slotGroup.begin() + task.slotBegin, task.slotCount,
                        model.hierStateCut ? 1 + static_cast<std::size_t>(schedule.stateCut->physicalCcdOfLane(task.thread)) :
                        model.stateCut ? 1 + schedule.stateCut->lane[schedule.compute[task.slotBegin]] :
                                         1 + task.thread / ccdSize);
    }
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
            const auto firstHelper = functions.size();
            const auto& members = schedule.nodes[node].members;
            const bool coldTask = share && members.size() >= 64 && shape.activity.stickyEnable.contains(node) &&
                std::ranges::any_of(members, [&](auto op) { return graph.opKind(op) == dialect::grhsim::op::systemTask; });
            if (share && shape.activity.eventTwoLayer && node < shape.activity.nodePublications.size() &&
                shape.nodeSegments[node].ends.empty()) {
                reduceConstantChanges(shape, node, slot);
                compactBytePublications(graph, schedule.nodes[node], shape.activity.nodePublications[node],
                                        shape.nodes[node], slot);
            }
            local = takeComputeBody(functions, shape, node, options.dynamicCounts,
                                    options.maxFunctionOps, provenance, origin);
            if (coldTask) {
                // The whole private argument frame is under the cut. Keep
                // the call site small even when it fits the inline budget.
                const auto call = addByteNode(functions, node, std::move(local), origin);
                local = {ModelStatement{"            " + call, origin}};
                for (auto i = firstHelper; i < functions.size(); ++i) {
                    functions[i].cold = true;
                    if (!slotGroup.empty() && !wakeHints.enabled) functions[i].cacheGroup = slotGroup[slot];
                }
                continue;
            }
            std::size_t size = 0;
            for (const auto& statement : local) size += statement.code.size() + 1;
            const bool coldProfileNode = wakeHints.isColdNode(node);
            const bool inlineBody = small && (options.dynamicCounts || size <= nodeBudget) && inlineBudget.fits(local);
            if (share) {
                if (((model.stateCut && !model.hierStateCut) || !schedule.mtasks) && shape.nodeSegments[node].ends.empty())
                    candidates[slot] = parseSharedBody(shape, local);
                candidates[slot].outlined = !inlineBody;
            } else if (!inlineBody) {
                const auto call = addByteNode(functions, node, std::move(local), origin);
                local = {ModelStatement{"            " + call, origin}};
            }
            for (auto i = firstHelper; i < functions.size(); ++i) {
                if (coldProfileNode) {
                    functions[i].cold = true;
                    functions[i].cacheGroup = 0;
                } else if (!slotGroup.empty()) {
                    functions[i].cacheGroup = slotGroup[slot];
                }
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
    DormantTask dormant;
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
    if (parallel && (!model.stateCut || model.hierStateCut) && !options.dynamicCounts) {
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
        if (share && model.cacheGroups == 2 && !model.stateCut)
            dormant.plan(graph, schedule, shape, keepAll, order);
        std::vector<std::uint32_t> taskOfSlot(schedule.compute.size());
        for (const auto& task : tasks)
            std::fill_n(taskOfSlot.begin() + task.slotBegin, task.slotCount, task.id);
        const auto& end = shape.activity.taskEnd;
        const bool byPart = model.cacheGroups > 1 && !shape.activity.taskBytes.empty();
        chainOrdered.assign(byPart ? shape.activity.taskBytes.size() : bytes, false);
        std::vector<std::vector<std::uint32_t>> extPubs(chainOrdered.size());
        const auto addPub = [&](partition::NodeId u, partition::NodeId v) {
            if (u == partition::noNode) return;
            const auto slot = shape.activity.slots[v];
            const auto byte = byPart ? shape.activity.byteIndex(slot) : slot / 8;
            const auto source = end[shape.activity.slots[u]];
            if ((!byPart && end[byte * 8] < (byte + 1) * 8) || end[slot] == source) return;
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
        for (std::size_t b = 0; b < extPubs.size(); ++b) {
            if (!byPart && end[b * 8] < (b + 1) * 8) continue;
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
    if (share && parallel && (!model.stateCut || model.hierStateCut)) {
        planes = separatePublishers(model, schedule, shape.activity, order, bodies, outlinedHelpers);
        coalesceRouteOrRuns(bodies, outlinedHelpers, shape.activity);
        simplify::parallelFor(bodies.size(), threads, [&](std::size_t slot) {
            if (!shape.nodeSegments[schedule.compute[slot]].ends.empty()) return;
            const bool outlined = candidates[slot].outlined;
            candidates[slot] = parseSharedBody(shape, bodies[slot]);
            candidates[slot].outlined = outlined;
        });
    } else if (parallel && (!model.stateCut || model.hierStateCut)) {
        coalesceRouteOrRuns(bodies, outlinedHelpers, shape.activity);
    }
    // Match only after the publisher planes and synchronization choices
    // are final. A singleton frame shape cannot save a segment definition.
    std::vector<std::size_t> framed;
    std::map<std::pair<std::size_t, std::size_t>, unsigned> layouts;
    const auto layoutKey = [&](std::size_t slot) {
        const auto& layout = shape.nodeSegments[schedule.compute[slot]];
        return std::pair{layout.fields.size(), layout.ends.size()};
    };
    for (std::size_t slot = 0; slot < candidates.size(); ++slot) {
        if (!candidates[slot].outlined || shape.nodeSegments[schedule.compute[slot]].ends.empty()) continue;
        framed.push_back(slot);
        ++layouts[layoutKey(slot)];
    }
    simplify::parallelFor(framed.size(), threads, [&](std::size_t i) {
        const auto slot = framed[i];
        if (layouts.at(layoutKey(slot)) < 2) return;
        const auto node = schedule.compute[slot];
        const auto& layout = shape.nodeSegments[node];
        // A second level of dispatch would also need its own shared ABI.
        if (layout.ends.size() > options.maxFunctionOps ||
            (shape.activity.eventTwoLayer && layout.ends.size() > 64)) return;
        const auto& group = outlinedHelpers[slot / 8];
        const auto name = "compute_node_" + std::to_string(node) + "_segment_0";
        const auto first = std::ranges::find(group, name, &ModelFunction::name);
        if (first == group.end() || static_cast<std::size_t>(group.end() - first) < layout.ends.size()) return;
        auto& candidate = candidates[slot];
        candidate = parseSharedBody(shape, bodies[slot], {first, layout.ends.size()}, &layout, node);
        candidate.outlined = true;
    });
    auto calls = shareBodies(model, shape, schedule.compute, candidates, sharedHelpers, chainOrdered, slotGroup);
    for (const auto slot : framed) {
        if (calls[slot].group == partition::noNode) continue;
        const auto node = schedule.compute[slot];
        const auto prefix = "compute_node_" + std::to_string(node) + "_segment_";
        std::erase_if(outlinedHelpers[slot / 8], [&](const auto& fn) { return fn.name.starts_with(prefix); });
        shape.nodeSegments[node].fields.clear();
    }
    for (std::size_t slot = 0; slot < candidates.size(); ++slot) {
        if (!candidates[slot].outlined || calls[slot].group != partition::noNode) continue;
        auto& local = bodies[slot];
        const auto node = schedule.compute[slot];
        const auto call = addByteNode(outlinedHelpers[slot / 8], node, std::move(local), {});
        if (wakeHints.isColdNode(node)) {
            outlinedHelpers[slot / 8].back().cold = true;
            outlinedHelpers[slot / 8].back().cacheGroup = 0;
        } else if (!slotGroup.empty()) {
            outlinedHelpers[slot / 8].back().cacheGroup = slotGroup[slot];
        }
        local = {"            " + call};
    }
    if (share && parallel && model.cacheGroups == 2 && !model.stateCut) {
        for (auto& body : bodies) guardEmptyPublications(body);
        for (auto& group : outlinedHelpers)
            for (auto& function : group) guardEmptyPublications(function.statements);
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

        const auto physByte = shape.activity.byteIndex(begin);
        const auto active = "active_[" + std::to_string(physByte) + "]";
        const auto* hotPlan = shape.activity.hotPlan ? &*shape.activity.hotPlan : nullptr;
        const auto hotByte = (hotPlan && physByte < hotPlan->bytes.size())
            ? hotPlan->bytes[physByte]
            : ActivityPlan::HotByte{};
        const std::uint8_t sliceMask = static_cast<std::uint8_t>(((1U << count) - 1U) << bitBegin);
        const std::uint8_t directMask = static_cast<std::uint8_t>(hotByte.permanentlyDirect & sliceMask);
        const std::uint8_t followerMask = static_cast<std::uint8_t>(hotByte.guardFollowers & sliceMask);
        const bool allDirect = hotPlan && uniform && directMask == sliceMask && directMask != 0 &&
                               !options.dynamicCounts && !shape.activity.perfCounters;
        const bool mixedDirect = hotPlan && directMask != 0 && !allDirect &&
                                 !options.dynamicCounts && !shape.activity.perfCounters;

        auto& group = groups[byte];
        group.origin = nodeOrigin(schedule, nodes.front(), provenance);
        std::size_t line = 2; // The two header lines are inserted after choosing the batch.
        const auto emit = [&](ModelStatement statement) { append(group, statement, line); };
        const std::string access = parallel && (count == 8 || !shape.activity.taskBytes.empty())
            ? "grh_runtime::Sync<false>" : "Sync";
        const bool exclusive = uniform && !shape.activity.taskBytes.empty();
        if (allDirect) {
            emit("    {");
            emit("        [[maybe_unused]] std::uint8_t pendingByte = " + std::to_string(directMask) + "U;");
        } else if (mixedDirect) {
            emit("    const auto activeByte = " + access + "::loadByte(" + active + ");");
            const std::string selected = uniform && bitBegin == 0 && count == 8 ? "activeByte" :
                "static_cast<std::uint8_t>(activeByte & eligibleByte)";
            if (uniform) {
                emit("    if (" + selected + " != 0) " + access + "::clearByte(" + active +
                     (exclusive ? ", 255U);" : ", eligibleByte);"));
                emit("    {");
                emit("        auto pendingByte = static_cast<std::uint8_t>(" + selected + " | " +
                     std::to_string(directMask) + "U);");
            } else {
                emit("    const auto forcedByte = static_cast<std::uint8_t>(eligibleByte & " +
                     std::to_string(directMask) + "U);");
                emit("    const auto liveByte = " + selected + ";");
                emit("    if (static_cast<std::uint8_t>(liveByte | forcedByte) != 0) {");
                emit("        auto pendingByte = static_cast<std::uint8_t>(liveByte | forcedByte);");
                emit("        if (liveByte != 0) " + access + "::clearByte(" + active + ", eligibleByte);");
            }
        } else {
            emit("    const auto activeByte = " + access + "::loadByte(" + active + ");");
            if (options.dynamicCounts) {
                emit("    ++grh_count_scanned_words_;");
                emit("    grh_count_nonempty_words_ += activeByte != 0;");
            }
            const std::string selected = uniform && bitBegin == 0 && count == 8 ? "activeByte" :
                "static_cast<std::uint8_t>(activeByte & eligibleByte)";
            if (wakeHints.enabled) {
                emit("    if (" + wakeHints.condForSpan(selected + " != 0", begin, begin + count, -1) + ") {");
            } else if (parallel && selected == "activeByte") {
                emit("    if (activeByte != 0) {");
            } else {
                emit("    if (__builtin_expect(" + selected + " != 0, 0)) {");
            }
            emit("        auto pendingByte = " + selected + ";");
            emit("        " + access + "::clearByte(" + active + (exclusive ? ", 255U);" : ", eligibleByte);"));
            if (options.dynamicCounts) emit("        ++grh_count_eligible_words_;");
        }
        const bool groupTests = parallel && model.cacheGroups == 2 && !model.stateCut && share;
        std::size_t groupEnd = 0;
        for (std::size_t bit = 0; bit < count; ++bit) {
            const auto node = nodes[bit];
            const auto slot = begin + bit;
            const std::uint8_t bitMask = static_cast<std::uint8_t>(1U << (bitBegin + bit));
            if (groupTests && bit >= groupEnd) {
                groupEnd = bit;
                while (groupEnd < count && groupEnd - bit < 4) {
                    const auto& next = calls[begin + groupEnd];
                    if (next.group != partition::noNode && (next.run != 1 || next.sparseMask)) break;
                    const auto nextNode = nodes[groupEnd];
                    const std::uint8_t nextMask = static_cast<std::uint8_t>(1U << (bitBegin + groupEnd));
                    if (hotPlan && (((directMask & nextMask) != 0 && (allDirect || uniform)) ||
                                    hotPlan->nodes[nextNode].mode == ActivityPlan::HotMode::GuardedGroup))
                        break;
                    ++groupEnd;
                }
                if (groupEnd - bit >= 3) {
                    const auto mask = ((1U << (groupEnd - bit)) - 1U) << (bitBegin + bit);
                    emit("        if ((pendingByte & " + std::to_string(mask) + "U) != 0) {");
                } else {
                    groupEnd = 0;
                }
            }
            if (share && calls[slot].group != partition::noNode) {
                const auto& call = calls[slot];
                if (!call.run) continue;
                if (call.run > 1 || call.sparseMask) {
                    // If this shared helper run overlaps any GuardGroup, expand leader bits into pendingByte
                    // so the helper executes all guarded followers cleanly with zero helper fragmentation!
                    if (hotPlan && followerMask != 0) {
                        const std::uint8_t runMask = static_cast<std::uint8_t>(((1U << call.run) - 1U) << (bitBegin + bit));
                        if ((followerMask & runMask) != 0) {
                            for (std::size_t k = 0; k < call.run; ++k) {
                                const auto mNode = nodes[bit + k];
                                const auto& hn = hotPlan->nodes[mNode];
                                if (hn.mode == ActivityPlan::HotMode::GuardedGroup &&
                                    hotPlan->groups[hn.group].firstSlot == begin + bit + k) {
                                    const auto& grp = hotPlan->groups[hn.group];
                                    emit("        if (pendingByte & " + std::to_string(grp.leaderBit) +
                                         "U) pendingByte |= " + std::to_string(grp.memberMask) + "U;");
                                }
                            }
                        }
                    }
                    // This helper consumes a snapshot of just these rows.
                    // Never prefilter a helper that can update pendingByte.
                    const auto run = nodes.subspan(bit, call.run);
                    const bool sticky = shape.stickyWrites.contains(node);
                    auto filter = call.run >= 4 && !call.usesPending && shape.activity.eventTwoLayer ?
                        writeRangeMask(sticky ? shape.stickyWrites : shape.privateWrites, run) : std::string{};
                    std::string guard;
                    if (sticky && !filter.empty()) {
                        guard = sharedStickyCut(shape, run);
                        if (guard.empty()) filter.clear();
                    }
                    if (!guard.empty()) {
                        // This range shares a byte with unrelated work. Restore
                        // only its eligible live bits before narrowing the mask.
                        const auto mask = ((1U << call.run) - 1U) << (bitBegin + bit);
                        emit("        if (" + guard + ") {");
                        emit("            " + access + "::orByte(" + active + ", pendingByte & " +
                             std::to_string(mask) + "U);");
                    }
                    emit(call.dispatch(bitBegin + bit, filter));
                    if (!guard.empty()) emit("        }");
                    bit += call.run - 1;
                    continue;
                }
                if (!candidates[slot].outlined && candidates[slot].key.size() < 1200)
                    calls[slot].group = partition::noNode;
                else
                    bodies[slot] = {call.dispatch(bitBegin + bit)};
            }
            if (hotPlan && (directMask & bitMask) != 0 && (allDirect || uniform)) {
                emit("        {");
                for (const auto& statement : bodies[slot]) append(group, statement, line);
                emit("        }");
                continue;
            }
            if (hotPlan && hotPlan->nodes[node].mode == ActivityPlan::HotMode::GuardedGroup) {
                const auto& grp = hotPlan->groups[hotPlan->nodes[node].group];
                if (slot == grp.firstSlot && bit + grp.memberCount <= count) {
                    // Check that none of the remaining group members start a multi-row shared helper.
                    bool canGroupEmit = true;
                    for (std::uint32_t k = 1; k < grp.memberCount; ++k) {
                        if (share && calls[slot + k].group != partition::noNode &&
                            (calls[slot + k].run > 1 || calls[slot + k].sparseMask)) {
                            canGroupEmit = false;
                            break;
                        }
                    }
                    if (canGroupEmit) {
                        auto origin = nodeOrigin(schedule, node, provenance);
                        emit({"        if ((pendingByte & " + std::to_string(grp.leaderBit) + "U) != 0) {", origin});
                        for (std::uint32_t k = 0; k < grp.memberCount; ++k) {
                            const auto mSlot = slot + k;
                            if (k > 0 && share && calls[mSlot].group != partition::noNode) {
                                const auto& mCall = calls[mSlot];
                                if (!candidates[mSlot].outlined && candidates[mSlot].key.size() < 1200)
                                    calls[mSlot].group = partition::noNode;
                                else
                                    bodies[mSlot] = {mCall.dispatch(bitBegin + bit + k)};
                            }
                            emit("            {");
                            for (const auto& statement : bodies[mSlot]) append(group, statement, line);
                            emit("            }");
                        }
                        emit("        }");
                        bit += grp.memberCount - 1;
                        continue;
                    }
                }
                if (slot != grp.firstSlot) {
                    // Fallback if a member started a multi-row helper: leader already expanded or guards it.
                    auto origin = nodeOrigin(schedule, node, provenance);
                    emit({"        if ((pendingByte & " + std::to_string(grp.leaderBit) + "U) != 0) {", origin});
                    for (const auto& statement : bodies[slot]) append(group, statement, line);
                    emit("        }");
                    continue;
                }
            }
            auto origin = nodeOrigin(schedule, node, provenance);
            // Keep inline arms >= 256B in exact `if ((pendingByte & M) != 0) {` form so
            // grhsim-progsynth's optimizePendingByteArms matches them cleanly; apply
            // __builtin_expect on outlined/compact cold (<0.05) and compact hot (>=0.35) arms.
            std::string slotCond = "(pendingByte & " + std::to_string(bitMask) + "U) != 0";
            if (wakeHints.enabled) {
                std::size_t inlineLen = 0;
                for (const auto& st : bodies[slot]) inlineLen += st.code.size() + 1;
                if (inlineLen < 256) {
                    if (wakeHints.isHotNode(node))
                        slotCond = "__builtin_expect(" + slotCond + ", 1)";
                    else if (wakeHints.isColdNode(node))
                        slotCond = "__builtin_expect(" + slotCond + ", 0)";
                }
            }
            emit({"        if (" + slotCond + ") {", origin});
            if (shape.activity.perfCounters) emit("            " + shape.activity.countPerf("computeBatchExecCount"));
            for (const auto& statement : bodies[slot]) append(group, statement, line);
            emit("        }");
            if (bit + 1 == groupEnd) emit("        }");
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
    std::vector<std::uint8_t> byteHasDirect(bytes, 0);
    std::vector<std::uint8_t> byteHasHot(bytes, 0);
    if (shape.activity.hotPlan) {
        const auto& hp = *shape.activity.hotPlan;
        for (std::size_t slot = 0; slot < schedule.compute.size(); ++slot) {
            const auto pb = shape.activity.byteIndex(slot);
            if (pb >= hp.bytes.size()) continue;
            const auto bitMask = static_cast<std::uint8_t>(1U << (slot % 8));
            if ((hp.bytes[pb].permanentlyDirect & bitMask) != 0) {
                byteHasDirect[slot / 8] = 1;
                byteHasHot[slot / 8] = 1;
            }
            if ((hp.bytes[pb].guardFollowers & bitMask) != 0)
                byteHasHot[slot / 8] = 1;
        }
    }
    const auto lanes = (model.stateCut && !model.hierStateCut) ? schedule.stateCut->sliceCount() : model.simThreads;
    std::vector<ThreadSequence> sequences(lanes);
    // Keep each worker's instruction stream contiguous in archive order.
    std::vector<std::vector<ModelFunction>> batches(lanes);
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
                if (header.uniform && first.run == 8 && !first.usesPending && !byteHasHot[i]) {
                    while (stop < end && headers[stop].uniform && gates[stop] == gates[i] && !byteHasHot[stop]) {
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
                        groups[i].code = "if (" + wakeHints.condForSpan(test, i * 8, stop * 8, 0) + ") {\n    compute_shared_bytes_" +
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
        const bool batchHasDirect = std::any_of(byteHasDirect.begin() + begin, byteHasDirect.begin() + end,
                                                [](std::uint8_t v) { return v != 0; });
        const bool singleWord = !batchHasDirect && same && end - begin == bytesPerWord;
        if (!singleWord)
            addByteGuards(groups, gates, begin, end, options.dynamicCounts, allGated, uniformGate, start, stop,
                          byteHasDirect, &wakeHints);
        Code batch(std::make_move_iterator(groups.begin() + begin), std::make_move_iterator(groups.begin() + end));
        auto origin = scaffold(firstOrigin(batch));
        const auto thread = (model.stateCut && !model.hierStateCut) ? schedule.stateCut->lane[schedule.compute[start]] :
                                             task ? task->thread : 0;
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
        if (model.stateCut && !model.hierStateCut) batches[thread].back().cacheGroup = 1 + thread;
        else if (model.cacheGroups > 1)
            batches[thread].back().cacheGroup = 1 + thread / (model.simThreads / model.cacheGroups);
        const auto firstWord = begin / bytesPerWord;
        const auto endWord = (end + bytesPerWord - 1) / bytesPerWord;
        std::string call;
        const bool wideGuard = !batchHasDirect && aligned;
        if (!batchHasDirect && !wideGuard && !options.dynamicCounts && !shape.activity.taskBytes.empty() && end - begin >= 2) {
            // A split logical byte has its own physical part at either end.
            // Follow the first mapping once and scan the contiguous task span.
            const auto head = std::to_string(shape.activity.byteIndex(start));
            const auto span = std::to_string(end - begin);
            const auto test = end - begin <= 32 ? "hasByteActivity<" + span + ">(" + head + ")" :
                "hasByteActivitySpan(" + head + ", " + span + "U)";
            call = "if (" + wakeHints.condForSpan(test, start, stop, 0) + ") ";
        }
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
    std::unordered_map<std::uint32_t, std::uint64_t> pullByteCcds;
    if (model.stateCut) skeleton_detail::addStateTransfers(model, schedule, shape, &pullByteCcds);
    emitEventDispatch(graph, model, sequences, schedule, uses, shape, trackTopActive, planes, dormant, &wakeHints,
                      model.hierStateCut ? &pullByteCcds : nullptr);
    if (wakeHints.enabled) {
        for (auto& fn : model.functions) {
            if (!fn.isPublic && fn.name.starts_with("initialize_storage")) {
                fn.cold = true;
                fn.cacheGroup = 0;
            }
        }
    }
    addFunction(model.functions, "bool", "p_compute", "bool has_event",
                {"return has_event ? p_compute_event() : p_compute_top();"});
    emitSharedHelpers(model, sharedHelpers);
    for (auto& group : outlinedHelpers) appendFunctions(model.functions, std::move(group));
    if (model.stateCut) skeleton_detail::localizeRoundFlags(model, shape);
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
    if (shape.activity.gsimByteDispatch)
        addGsimByteCompute(model, graph, schedule, shape, options, threads);
    for (partition::NodeId node = 0; node < shape.nodeSegments.size(); ++node) {
        const auto& segments = shape.nodeSegments[node];
        if (segments.fields.empty()) continue;
        auto declaration = "struct " + computeFrame(node, shape) + " {\n";
        for (const auto& field : segments.fields) declaration += "    " + field + "\n";
        model.declarations.push_back(declaration + "};");
    }
    if (shape.activity.gsimByteDispatch) {
        if (const unsigned guardMode = resolveGuardSharedStores(model); guardMode >= 1U)
            guardComputeSilentStores(model.functions, guardMode, threads);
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
    const auto& bank = shape.bank;
    for (auto& row : bank) shape.nba.at(row.state).clear();
    auto emitBank = [&](Code& code, size_t lane, size_t count) {
        auto split = [&](size_t t) { return std::min(bank.size(), ((bank.size()+7)/8*t/count)*8); };
        for (size_t i=split(lane); i<split(lane+1);) {
            auto end=i+1;
            while(end<split(lane+1) && bank[end].fire==bank[i].fire) ++end;
            auto pool = [&](const std::string& cell) { return cell.substr(0,cell.find('[')); };
            auto state=pool(bank[i].cell), delta=pool(bank[i].delta);
            const auto sub = [](size_t n){return "["+std::to_string(n)+"]";};
            for(auto j=i;j<end;++j)
                if(bank[j].cell!=state+sub(j) || bank[j].delta!=delta+sub(j))
                    throw std::logic_error("Noncontiguous bank layout");
            std::string block = "if (has_event && " + bank[i].fire + ") {\n";
            block += "for (std::size_t r = "+std::to_string(i)+"; r < "+std::to_string(end)+
                              "; ++r) "+state+"[r] += "+delta+"[r];\n";
            while(i<end) {
                auto j=i+1;
                while(j<end && bank[j].clear==bank[i].clear && bank[j].resetValue==bank[i].resetValue) ++j;
                block += "if (__builtin_expect("+bank[i].clear+" != 0, 0)) std::fill_n(&"+
                                  bank[i].cell+", "+std::to_string(j-i)+", UINT64_C("+std::to_string(bank[i].resetValue)+"));\n";
                i=j;
            }
            code.emplace_back(block + "}");
        }
    };
    const bool eventTwoLayer = shape.activity.eventTwoLayer;
    const auto parameters = std::string(eventTwoLayer ? "[[maybe_unused]] bool has_event, bool& " : "bool& ") + flag;
    const auto arguments = eventTwoLayer ? "has_event, " + flag : flag;
    // Each state has exactly one owner. Shared dirty masks use Sync and
    // continuation is reduced by the pool after the last state commits.
    if (isSparseCommitActive(model, shape)) {
        const auto& sc = *shape.sparseCommit;
        model.privateMembers.emplace_back("bool nba_committed_ = false;");
        model.privateMembers.emplace_back("enum class CommitState : std::uint8_t { Legacy, Staging, Staged, Complete };");
        model.privateMembers.emplace_back("CommitState commit_state_ = CommitState::Legacy;");
        std::vector<std::uint32_t> sparseOwnerLanes;
        for (const auto& lane : sc.lanes) {
            if (lane.stateCount == 0) continue;
            sparseOwnerLanes.push_back(lane.lane);
            std::string def = "struct alignas(64) SparseLane_" + std::to_string(lane.lane) + " {\n"
                              "    std::uint64_t dirty[" + std::to_string(lane.dirtyWords) + "]{};\n";
            if (lane.typedCounts[3]) def += "    std::uint64_t next64[" + std::to_string(lane.typedCounts[3]) + "]{};\n";
            if (lane.typedCounts[2]) def += "    std::uint32_t next32[" + std::to_string(lane.typedCounts[2]) + "]{};\n";
            if (lane.typedCounts[1]) def += "    std::uint16_t next16[" + std::to_string(lane.typedCounts[1]) + "]{};\n";
            if (lane.typedCounts[0]) def += "    std::uint8_t next8[" + std::to_string(lane.typedCounts[0]) + "]{};\n";
            def += "};";
            model.privateMembers.emplace_back(std::move(def));
            model.privateMembers.emplace_back("SparseLane_" + std::to_string(lane.lane) +
                                              " sparse_lane_" + std::to_string(lane.lane) + "_{};");
        }
        // Distribute remaining legacy NBA states + demand bank across CCD-0 lanes (or lane 0 if root-only).
        const auto coresPerCcd = std::max<std::size_t>(1, model.simThreads / model.cacheGroups);
        const auto legacyMode = resolveLegacyNbaMode();
        std::vector<std::size_t> legacyStates;
        std::size_t totalLegacyStmts = 0;
        for (std::size_t s = 0; s < shape.nba.size(); ++s) {
            if (s < sc.isLegacyState.size() && sc.isLegacyState[s] && !shape.nba[s].empty()) {
                legacyStates.push_back(s);
                totalLegacyStmts += shape.nba[s].size();
            }
        }
        const bool rootOnlyLegacy = (legacyMode == LegacyNbaMode::Root) ||
            (legacyMode == LegacyNbaMode::Auto && totalLegacyStmts <= 24 && bank.empty());
        const std::size_t legacyLaneCount = rootOnlyLegacy ? 1 : std::min<std::size_t>(model.simThreads, coresPerCcd);
        std::vector<std::vector<std::size_t>> laneLegacyStates(model.simThreads);
        if (!legacyStates.empty()) {
            std::ranges::stable_sort(legacyStates, [&](std::size_t a, std::size_t b) {
                return shape.nba[a].size() > shape.nba[b].size();
            });
            std::vector<std::size_t> laneWeight(legacyLaneCount, 0);
            for (auto s : legacyStates) {
                const auto best = static_cast<std::size_t>(
                    std::min_element(laneWeight.begin(), laneWeight.end()) - laneWeight.begin());
                laneLegacyStates[best].push_back(s);
                laneWeight[best] += std::max<std::size_t>(1, shape.nba[s].size());
            }
        }
        std::vector<std::uint32_t> legacyActiveLanes;
        std::vector<std::uint32_t> allCommitLanes;
        for (std::size_t lane = 0; lane < model.simThreads; ++lane) {
            const bool hasBank = !bank.empty() && lane < legacyLaneCount;
            const bool hasLegacy = !laneLegacyStates[lane].empty() || hasBank;
            const bool hasSparse = lane < sc.lanes.size() && sc.lanes[lane].stateCount > 0;
            if (hasLegacy) legacyActiveLanes.push_back(static_cast<std::uint32_t>(lane));
            if (hasLegacy || hasSparse) allCommitLanes.push_back(static_cast<std::uint32_t>(lane));
        }

        // Emit cold discard helper clearing all nonempty dirty words on abort / deferred tasks / exception.
        Code discardBody;
        for (const auto laneId : sparseOwnerLanes) {
            const auto& lane = sc.lanes[laneId];
            for (std::uint32_t w = 0; w < lane.dirtyWords; ++w)
                discardBody.emplace_back("sparse_lane_" + std::to_string(laneId) + "_.dirty[" +
                                         std::to_string(w) + "] = 0ULL;");
        }
        discardBody.emplace_back("commit_state_ = CommitState::Legacy;");
        discardBody.emplace_back("nba_committed_ = false;");
        addFunction(model.functions, "[[gnu::cold]] void", "discard_sparse_commit", "", std::move(discardBody));

        // Emit per-lane commit function (legacy/bank + adaptive sparse drain) for EVERY active commit lane.
        for (const auto lane : allCommitLanes) {
            const auto first = model.functions.size();
            const std::string child = "p_commit_lane_" + std::to_string(lane);
            Code body;
            if (!bank.empty() && lane < legacyLaneCount)
                emitBank(body, lane, legacyLaneCount);
            for (auto s : laneLegacyStates[lane]) {
                auto statements = takeCode(shape.nba[s], model.provenanceGraph);
                for (auto& statement : statements) body.push_back(std::move(statement));
            }
            if (lane < sc.lanes.size() && sc.lanes[lane].stateCount > 0) {
                const auto& sl = sc.lanes[lane];
                for (std::uint32_t w = 0; w < sl.dirtyWords; ++w) {
                    std::vector<std::uint32_t> wordEntries;
                    for (const auto ei : sl.entryIndices)
                        if (sc.entries[ei].dirtyWord == w) wordEntries.push_back(ei);
                    if (wordEntries.empty()) continue;
                    const std::string laneRef = "sparse_lane_" + std::to_string(lane) + "_";
                    const std::string dRef = laneRef + ".dirty[" + std::to_string(w) + "]";
                    std::string wordCode;
                    if (wordEntries.size() == 1) {
                        const auto& e = sc.entries[wordEntries.front()];
                        wordCode = "if (__builtin_expect(" + dRef + " != 0ULL, 0)) {\n"
                                   "    auto& grh_sl = " + laneRef + ";\n"
                                   "    " + dRef + " = 0ULL;\n" +
                                   e.commitCode +
                                   "}";
                    } else if (wordEntries.size() <= 8) {
                        wordCode = "if (const std::uint64_t grh_dm = " + dRef + "; __builtin_expect(grh_dm != 0ULL, 0)) {\n"
                                   "    auto& grh_sl = " + laneRef + ";\n"
                                   "    " + dRef + " = 0ULL;\n";
                        for (const auto ei : wordEntries) {
                            const auto& e = sc.entries[ei];
                            wordCode += "    if (grh_dm & UINT64_C(" + std::to_string(e.dirtyBit) + ")) " + e.commitCode;
                        }
                        wordCode += "}";
                    } else {
                        wordCode = "if (std::uint64_t grh_dm = " + dRef + "; __builtin_expect(grh_dm != 0ULL, 0)) {\n"
                                   "    auto& grh_sl = " + laneRef + ";\n"
                                   "    " + dRef + " = 0ULL;\n"
                                   "    do {\n"
                                   "        const unsigned grh_bit = static_cast<unsigned>(__builtin_ctzll(grh_dm));\n"
                                   "        grh_dm &= grh_dm - 1ULL;\n"
                                   "        switch (grh_bit) {\n";
                        for (const auto ei : wordEntries) {
                            const auto& e = sc.entries[ei];
                            wordCode += "        case " + std::to_string(e.slotInOwner & 63U) + ": " +
                                        e.commitCode + " break;\n";
                        }
                        wordCode += "        default: break;\n"
                                    "        }\n"
                                    "    } while (grh_dm);\n"
                                    "}";
                    }
                    body.emplace_back(std::move(wordCode));
                }
            }
            body = splitBody(model.functions, child, parameters, arguments, "", std::move(body),
                             options.maxFunctionOps);
            body.insert(body.begin(), "bool " + flag + " = false;");
            body.insert(body.begin(), "constexpr bool has_event = true;");
            body.emplace_back("return " + flag + ";");
            addFunction(model.functions, "bool", child, "", std::move(body));
            if (model.cacheGroups > 1)
                for (auto i = first; i < model.functions.size(); ++i)
                    model.functions[i].cacheGroup = 1 + lane / coresPerCcd;
        }

        // Emit commit_lane(thread) covering ALL active commit lanes.
        Code commit{"switch (thread) {"};
        for (const auto lane : allCommitLanes) {
            const auto id = std::to_string(lane);
            commit.emplace_back("case " + id + ": return p_commit_lane_" + id + "();");
        }
        commit.emplace_back("default: return false;");
        commit.emplace_back("}");
        addFunction(model.functions, "bool", "commit_lane", "std::uint32_t thread", std::move(commit));

        // Emit decide_commit(dirtyCcdMask) using runtime-discovered topology_.threadCcd!
        auto laneArrayLiteral = [](const std::vector<std::uint32_t>& lanes, std::string_view name) {
            std::string s = "static constexpr std::array<std::uint32_t, " + std::to_string(lanes.size()) + "> " +
                            std::string(name) + "{";
            for (std::size_t i = 0; i < lanes.size(); ++i) {
                if (i) s += ", ";
                s += std::to_string(lanes[i]) + "U";
            }
            s += "};";
            return s;
        };
        Code decide{"if (runtime_.hasDeferredTasks()) { discard_sparse_commit(); return {0ULL, false, false, 0ULL}; }"};
        if (!shape.nbaTriggers.empty() && shape.nbaTriggers.size() <= 32) {
            std::string any;
            for (const auto& trigger : shape.nbaTriggers) {
                if (!any.empty()) any += " || ";
                any += "(" + trigger + " != 0)";
            }
            decide.emplace_back("if (!(" + any + ")) { discard_sparse_commit(); return {0ULL, false, false, 0ULL}; }");
        }
        if (legacyActiveLanes.empty()) {
            decide.emplace_back("const std::uint64_t legacyMask = 0ULL;");
        } else {
            decide.emplace_back(laneArrayLiteral(legacyActiveLanes, "kLegacyLanes"));
            decide.emplace_back("const std::uint64_t legacyMask = mt_pool_.ccdMaskForLaneList(kLegacyLanes);");
        }
        if (sc.dynamicMaskEnabled) {
            decide.emplace_back("const std::uint64_t sparseMask = dirtyCcdMask;");
        } else {
            decide.emplace_back(laneArrayLiteral(sparseOwnerLanes, "kSparseLanes"));
            decide.emplace_back("const std::uint64_t sparseMask = mt_pool_.ccdMaskForLaneList(kSparseLanes);");
        }
        decide.emplace_back("const std::uint64_t requiredMask = legacyMask | sparseMask;");
        decide.emplace_back("if (requiredMask == 0ULL) { commit_state_ = CommitState::Complete; nba_committed_ = true; return {0ULL, true, false, 0ULL}; }");
        decide.emplace_back("commit_state_ = CommitState::Staged;");
        const bool rootOnlyLegal = rootOnlyLegacy && legacyActiveLanes.size() <= 1 &&
            (legacyActiveLanes.empty() || legacyActiveLanes.front() == 0);
        const bool allowInlineDrain = sc.dynamicMaskEnabled && model.simThreads <= 64 &&
            (legacyActiveLanes.empty() || (totalLegacyStmts <= 24 && bank.empty()));
        if (allowInlineDrain) {
            std::uint64_t legacyLaneBits = 0ULL;
            for (const auto l : legacyActiveLanes)
                if (l < 64U) legacyLaneBits |= (UINT64_C(1) << l);
            decide.emplace_back("const std::uint64_t grh_comb = mt_pool_.lastDirtyLaneMask() | UINT64_C(" +
                                std::to_string(legacyLaneBits) + ");");
            decide.emplace_back("const std::uint64_t grh_inline = (grh_comb != 0ULL && "
                                "static_cast<unsigned>(__builtin_popcountll(grh_comb)) <= mt_pool_.sparseInlineMaxLanes()) "
                                "? grh_comb : 0ULL;");
            decide.emplace_back(std::string("return {requiredMask, true, ") +
                                (rootOnlyLegal ? "(dirtyCcdMask == 0ULL)" : "false") + ", grh_inline};");
        } else {
            decide.emplace_back(std::string("return {requiredMask, true, ") +
                                (rootOnlyLegal ? "(dirtyCcdMask == 0ULL)" : "false") + ", 0ULL};");
        }
        addFunction(model.functions, "grh_runtime::ThreadPool::CommitDecision", "decide_commit",
                    "std::uint64_t dirtyCcdMask", std::move(decide));

        // Emit cold fallback staging per sparse owner (reuses p_commit_lane_* -> ZERO duplicated notification .text!).
        for (const auto lane : sparseOwnerLanes) {
            const auto first = model.functions.size();
            const auto& sl = sc.lanes[lane];
            Code body;
            body.emplace_back("auto& grh_sl = sparse_lane_" + std::to_string(lane) + "_;");
            for (std::uint32_t w = 0; w < sl.dirtyWords; ++w)
                body.emplace_back("grh_sl.dirty[" + std::to_string(w) + "] = 0ULL;");
            body.emplace_back("if (" + sc.fireExpr + " != 0) {");
            for (std::uint32_t w = 0; w < sl.dirtyWords; ++w)
                body.emplace_back("    std::uint64_t grh_sd_" + std::to_string(w) + " = 0ULL;");
            for (const auto ei : sl.entryIndices)
                body.emplace_back(sc.entries[ei].stageCode);
            for (std::uint32_t w = 0; w < sl.dirtyWords; ++w)
                body.emplace_back("    grh_sl.dirty[" + std::to_string(w) + "] = grh_sd_" + std::to_string(w) + ";");
            body.emplace_back("}");
            body.emplace_back("return false;");
            addFunction(model.functions, "[[gnu::cold]] bool",
                        "p_nba_stage_fallback_" + std::to_string(lane), "", std::move(body));
            if (model.cacheGroups > 1)
                for (auto i = first; i < model.functions.size(); ++i)
                    model.functions[i].cacheGroup = 1 + lane / coresPerCcd;
        }
        Code stageDispatch{"switch (thread) {"};
        for (const auto lane : sparseOwnerLanes) {
            const auto id = std::to_string(lane);
            stageDispatch.emplace_back("case " + id + ": return p_nba_stage_fallback_" + id + "();");
        }
        stageDispatch.emplace_back("default: return false;");
        stageDispatch.emplace_back("}");
        addFunction(model.functions, "[[gnu::cold]] bool", "stage_fallback_lane", "std::uint32_t thread",
                    std::move(stageDispatch));

        // Emit cold fallback p_nba(has_event): 2-wave race-free reuse of p_commit_lane_*!
        Code fallback;
        if (shape.activity.observableEventPulses)
            fallback.emplace_back("need_event_ |= has_event;");
        fallback.emplace_back("if (!has_event || nba_committed_) return false;");
        if (!shape.nbaTriggers.empty() && shape.nbaTriggers.size() <= 32) {
            std::string any;
            for (const auto& trigger : shape.nbaTriggers) {
                if (!any.empty()) any += " || ";
                any += "(" + trigger + " != 0)";
            }
            fallback.emplace_back("if (!(" + any + ")) return false;");
        }
        fallback.emplace_back(laneArrayLiteral(sparseOwnerLanes, "kSparseLanes"));
        fallback.emplace_back(laneArrayLiteral(allCommitLanes, "kCommitLanes"));
        fallback.emplace_back("mt_pool_.run(4, [](void* p, std::uint32_t t) { return static_cast<Impl*>(p)->stage_fallback_lane(t); }, this, mt_pool_.ccdMaskForLaneList(kSparseLanes));");
        fallback.emplace_back("const bool again = mt_pool_.run(4, [](void* p, std::uint32_t t) { return static_cast<Impl*>(p)->commit_lane(t); }, this, mt_pool_.ccdMaskForLaneList(kCommitLanes));");
        fallback.emplace_back("commit_state_ = CommitState::Complete;");
        fallback.emplace_back("nba_committed_ = true;");
        fallback.emplace_back("return again;");
        addFunction(model.functions, "bool", "p_nba", "bool has_event", std::move(fallback));
        return;
    }
    if (hasHierLocalNba(model, shape)) {
        model.privateMembers.emplace_back("bool nba_committed_ = false;");
        const auto nbaLanes = model.simThreads;
        std::vector<std::vector<std::size_t>> laneStates(nbaLanes);
        const bool useOwners = (shape.nbaOwnerThread.size() == shape.nba.size());
        std::vector<std::size_t> states;
        for (std::size_t i = 0; i < shape.nba.size(); ++i)
            if (!shape.nba[i].empty()) states.push_back(i);
        if (useOwners) {
            for (auto s : states) laneStates[shape.nbaOwnerThread[s] % nbaLanes].push_back(s);
        } else {
            std::ranges::stable_sort(states, [&](std::size_t a, std::size_t b) {
                return shape.nba[a].size() > shape.nba[b].size();
            });
            std::vector<std::size_t> laneWeight(nbaLanes, 0);
            for (auto s : states) {
                const auto best = static_cast<std::size_t>(
                    std::min_element(laneWeight.begin(), laneWeight.end()) - laneWeight.begin());
                laneStates[best].push_back(s);
                laneWeight[best] += std::max<std::size_t>(1, shape.nba[s].size());
            }
        }
        std::vector<std::uint32_t> activeLanes;
        for (std::size_t lane = 0; lane < nbaLanes; ++lane) {
            const bool hasBank = !bank.empty() && lane == 0;
            if (!hasBank && laneStates[lane].empty()) continue;
            activeLanes.push_back(static_cast<std::uint32_t>(lane));
            const auto child = "p_nba_local_lane_" + std::to_string(lane);
            const auto first = model.functions.size();
            Code body;
            if (hasBank) emitBank(body, 0, 1);
            for (auto s : laneStates[lane]) {
                auto statements = takeCode(shape.nba[s], model.provenanceGraph);
                for (auto& statement : statements) body.push_back(std::move(statement));
            }
            body = splitBody(model.functions, child, parameters, arguments, "", std::move(body),
                             options.maxFunctionOps);
            body.insert(body.begin(), "bool " + flag + " = false;");
            body.insert(body.begin(), "constexpr bool has_event = true;");
            body.emplace_back("return " + flag + ";");
            addFunction(model.functions, "bool", child, "", std::move(body));
            const auto physL = std::max<std::size_t>(
                1, model.simThreads / std::max<std::size_t>(1, model.cacheGroups));
            for (auto i = first; i < model.functions.size(); ++i) {
                const auto ccd = model.cacheGroups > 1 ? (lane / physL) : 0;
                skeleton_detail::bindRoundFlagsForLane(model.functions[i], shape.activity, ccd);
                if (model.cacheGroups > 1)
                    model.functions[i].cacheGroup = 1 + ccd;
            }
        }
        Code commitDisp{"switch (thread) {"};
        for (auto lane : activeLanes) {
            const auto id = std::to_string(lane);
            commitDisp.emplace_back("case " + id + "U: return p_nba_local_lane_" + id + "();");
        }
        commitDisp.emplace_back("default: return false;\n}");
        addFunction(model.functions, "bool", "commit_local_nba_lane", "std::uint32_t thread", std::move(commitDisp));
        const auto physL = std::max<std::size_t>(
            1, model.simThreads / std::max<std::size_t>(1, model.cacheGroups));
        std::uint64_t activeCcdsMask = 0ULL;
        for (auto lane : activeLanes) {
            const auto ccd = model.cacheGroups > 1 ? (lane / physL) : 0;
            if (ccd < 64) activeCcdsMask |= (UINT64_C(1) << ccd);
            else activeCcdsMask = ~UINT64_C(0);
        }
        Code quiescent;
        if (shape.activity.observableEventPulses)
            quiescent.emplace_back("need_event_ = true;");
        quiescent.emplace_back("bool " + flag + " = false;");
        for (auto lane : activeLanes)
            quiescent.emplace_back(flag + " |= p_nba_local_lane_" + std::to_string(lane) + "();");
        if (activeCcdsMask)
            quiescent.emplace_back("join_round_flags(" + std::to_string(activeCcdsMask) + "ULL);");
        quiescent.emplace_back("return " + flag + ";");
        addFunction(model.functions, "bool", "commit_local_nba_quiescent", "", std::move(quiescent));
        Code fallback;
        if (shape.activity.observableEventPulses)
            fallback.emplace_back("need_event_ |= has_event;");
        fallback.emplace_back("if (!has_event || nba_committed_ || runtime_.hasDeferredExit()) return false;");
        fallback.emplace_back("const bool " + flag + " = commit_local_nba_quiescent();");
        fallback.emplace_back("nba_committed_ = true;");
        fallback.emplace_back("return " + flag + ";");
        addFunction(model.functions, "bool", "p_nba", "bool has_event", std::move(fallback));
        return;
    }
    if (model.parallelNba) {
        model.privateMembers.emplace_back("bool nba_committed_ = false;");
        const auto nbaLanes = resolveNbaLaneCount(model, shape);
        std::vector<std::size_t> states;
        for (std::size_t i = 0; i < shape.nba.size(); ++i)
            if (!shape.nba[i].empty()) states.push_back(i);
        // Assign NBA states across nbaLanes: use explicit owner thread in distributed mode
        // when provided by partitioner, else LPT-balance by statement weight across nbaLanes.
        std::vector<std::vector<std::size_t>> laneStates(nbaLanes);
        const bool useOwners = (nbaLanes == model.simThreads) &&
                               (shape.nbaOwnerThread.size() == shape.nba.size());
        if (useOwners) {
            for (auto s : states)
                laneStates[shape.nbaOwnerThread[s] % nbaLanes].push_back(s);
        } else {
            std::ranges::stable_sort(states, [&](std::size_t a, std::size_t b) {
                return shape.nba[a].size() > shape.nba[b].size();
            });
            std::vector<std::size_t> laneWeight(nbaLanes, 0);
            for (auto s : states) {
                const auto best = static_cast<std::size_t>(
                    std::min_element(laneWeight.begin(), laneWeight.end()) - laneWeight.begin());
                laneStates[best].push_back(s);
                laneWeight[best] += std::max<std::size_t>(1, shape.nba[s].size());
            }
        }
        auto pool = poolDispatch("p_nba_lane", nbaLanes, 4, [&](const auto& child, auto lane) {
            const auto first = model.functions.size();
            Code body;
            emitBank(body, lane, nbaLanes);
            for (auto s : laneStates[lane]) {
                auto statements = takeCode(shape.nba[s], model.provenanceGraph);
                for (auto& statement : statements) body.push_back(std::move(statement));
            }
            body = splitBody(model.functions, child, parameters, arguments, "", std::move(body),
                             options.maxFunctionOps);
            body.insert(body.begin(), "bool " + flag + " = false;");
            body.insert(body.begin(), "constexpr bool has_event = true;");
            body.emplace_back("return " + flag + ";");
            addFunction(model.functions, "bool", child, "", std::move(body));
            if (model.cacheGroups > 1)
                for (auto i = first; i < model.functions.size(); ++i)
                    model.functions[i].cacheGroup = 1 + lane / (model.simThreads / model.cacheGroups);
        });
        Code shouldCommit{"if (runtime_.hasDeferredTasks()) return false;"};
        if (!shape.nbaTriggers.empty() && shape.nbaTriggers.size() <= 32) {
            std::string any;
            for (const auto& trigger : shape.nbaTriggers) {
                if (!any.empty()) any += " || ";
                any += "(" + trigger + " != 0)";
            }
            shouldCommit.emplace_back("if (!(" + any + ")) return false;");
        }
        shouldCommit.emplace_back("nba_committed_ = true;");
        shouldCommit.emplace_back("return true;");
        addFunction(model.functions, "bool", "should_commit", "", std::move(shouldCommit));
        Code commit{"switch (thread) {"};
        for (std::size_t lane = 0; lane < nbaLanes; ++lane) {
            const auto id = std::to_string(lane);
            commit.emplace_back("case " + id + ": return p_nba_lane_" + id + "();");
        }
        commit.emplace_back("default: return false;");
        commit.emplace_back("}");
        addFunction(model.functions, "bool", "commit_lane", "std::uint32_t thread", std::move(commit));
        if (model.deferNegedge) {
            std::string prefix = "if (deferred_negedge_) {\n    bool again = false;\n";
            for (std::size_t lane = 0; lane < nbaLanes; ++lane)
                prefix += "    again |= p_nba_lane_" + std::to_string(lane) + "();\n";
            pool.insert(pool.begin(), prefix + "    return again;\n}");
        }
        if (!shape.nbaTriggers.empty() && shape.nbaTriggers.size() <= 32) {
            std::string any;
            for (const auto& trigger : shape.nbaTriggers) {
                if (!any.empty()) any += " || ";
                any += "(" + trigger + " != 0)";
            }
            pool.insert(pool.begin(), "if (!(" + any + ")) return false;");
        }
        pool.insert(pool.begin(), "if (!has_event || nba_committed_) return false;");
        if (shape.activity.observableEventPulses)
            pool.insert(pool.begin(), "need_event_ |= has_event;");
        addFunction(model.functions, "bool", "p_nba", "bool has_event", std::move(pool));
        return;
    }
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
    emitBank(dispatch, 0, 1);
    for (std::size_t i = 0; i < code.size(); ++i) {
        if (code[i].empty()) continue;
        dispatch.emplace_back("nba_state_" + std::to_string(i) + "(" + arguments + ");",
                              scaffold(firstOrigin(code[i].front().statements)));
        appendFunctions(model.functions, std::move(code[i]));
    }
    auto body = splitBody(model.functions, "p_nba", parameters, arguments, "",
                          std::move(dispatch), options.maxFunctionOps);
    if (model.hierStateCut && model.simThreads > 1 && !body.empty())
        body.insert(body.begin(), "mt_pool_.quiesceHierFast();");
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
    const auto commitMode = resolveCommitPlacementMode();
    if (commitMode == CommitPlacementMode::Serial) {
        model.parallelNba = false;
    } else if (!model.parallelNba && !model.stateCut && model.simThreads > 8 &&
               shape.activity.eventTwoLayer && shape.activity.parallel &&
               !model.dynamicCounts && !shape.activity.perfCounters && !model.sampleState &&
               model.nbaAllRegisters) {
        const auto minStates = (commitMode == CommitPlacementMode::Auto) ? resolveParallelNbaMinStates() : std::size_t{16};
        if (countEffectiveNbaStates(shape) >= minStates) model.parallelNba = true;
    }
    model.publicMembers.push_back("using RuntimeOptions = grh_runtime::RuntimeOptions;");
    model.publicMembers.push_back(model.className + "();");
    model.publicMembers.push_back("explicit " + model.className + "(const RuntimeOptions& options);");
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
        model.privateMembers.emplace_back("grh_runtime::ThreadPool mt_pool_;");
    constexpr std::string_view filePrefix = "grhsim_";
    model.privateMembers.push_back("grh_runtime::Runtime runtime_{\"" +
                                   model.fileStem.substr(filePrefix.size()) + "\"};");
    if (model.randomInit) {
        model.privateMembers.emplace_back("std::uint64_t init_seed_ = 1;");
        if (model.snapshot) model.snapshotFields.push_back("init_seed_");
        // SplitMix64 has no absorbing seed. Each row continues its declaration's stream.
        addFunction(model.functions, "std::uint64_t", "power_up_word", "std::uint64_t& state", {
            "auto word = (state += 0x9e3779b97f4a7c15ULL);",
            "word = (word ^ (word >> 30)) * 0xbf58476d1ce4e5b9ULL;",
            "word = (word ^ (word >> 27)) * 0x94d049bb133111ebULL;",
            "return word ^ (word >> 31);"
        });
    }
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
    if (model.simThreads > 1) init.emplace_back("mt_pool_.quiesceHierFast();");
    if (shape.residualX) {
        addPhase(model.functions, "fill_initial_x", shape.randomizeInitialX, options.maxFunctionOps,
                 model.provenanceGraph);
        model.privateMembers.emplace_back("bool initial_x_pending_ = false;");
        if (model.snapshot) model.snapshotFields.push_back("initial_x_pending_");
        init.emplace_back("initial_x_pending_ = true;");
        Code fill{"if (!initial_x_pending_) return;", "initial_x_pending_ = false;"};
        if (model.simThreads > 1) fill.emplace_back("mt_pool_.quiesceHierFast();");
        fill.emplace_back("fill_initial_x();");
        fill.insert(fill.end(), wake.begin(), wake.end());
        if (model.hasStateShadows) fill.emplace_back("sync_shadows();");
        addFunction(model.functions, "void", "randomize_initial_x", "", std::move(fill), true);
    }
    if (model.backdoor) {
        // Only schedule work. Resetting storage or detector history would lose the write.
        model.privateMembers.push_back("bool grh_backdoor_ready_ = false;");
        if (model.snapshot) model.snapshotFields.push_back("grh_backdoor_ready_");
        init.emplace_back("grh_backdoor_ready_ = false;");
        auto dirty = wake;
        if (model.simThreads > 1) dirty.insert(dirty.begin(), "mt_pool_.quiesceHierFast();");
        if (model.backdoor->deferredOutputs)
            dirty.emplace_back(dirtyAll("grh_output_dirty_", model.backdoor->deferredOutputs));
        if (model.hasStateShadows)
            dirty.emplace_back("sync_shadows();");
        addFunction(model.functions, "void", "backdoor_mark_all_dirty", "", std::move(dirty));
    }
    const auto& primary = shape.primaryClock;
    model.deferNegedge = primary && primary->defer && !model.evolution;
    if (model.deferNegedge) {
        model.privateMembers.emplace_back("bool deferred_negedge_ = false;");
        init.emplace_back("deferred_negedge_ = false;");
        addFunction(model.functions, "void", "flush_negedge", "", {
            "if (!deferred_negedge_) return;",
            "eval_step(true);",
            "deferred_negedge_ = false;"
        });
    }
    init.emplace_back("runtime_.reset();");
    if (shape.activity.perfCounters) init.emplace_back("perf_ = {};");
    std::move(wake.begin(), wake.end(), std::back_inserter(init));
    init.emplace_back("initialize_storage();");
    if (model.hasStateShadows) {
        init.emplace_back("init_shadow_pools();");
        init.emplace_back("sync_shadows();");
    }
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
    addFunction(model.functions, "void", "prepare_fork", "",
                model.simThreads > 1 ? Code{"mt_pool_.stop();"} : Code{}, true);
    addFunction(model.functions, "void", "resume_after_fork", "",
                model.simThreads > 1 ? Code{"mt_pool_.start();"} : Code{}, true);
    // Shadow bits are produced only by Compute and drained in the same branch.
    // A resample alone cannot wake top slots if clearing a pulse is unobservable.
    const bool skipIdleResample = shape.activity.eventTwoLayer && !shape.activity.observableEventPulses &&
        !options.dynamicCounts && !shape.activity.perfCounters && !model.sampleState &&
        shape.allNbaEventGated;
    if (model.evolution) {
        model.privateMembers.push_back("grh_evolution::Writer grh_evolution_;");
    }
    Code eval;
    if (model.backdoor) eval.emplace_back("grh_backdoor_ready_ = false;");
    if (model.evolution) {
        if (model.simThreads > 1)
            eval.emplace_back("if (grh_evolution_.needsPreSnapshot()) [[unlikely]] { mt_pool_.quiesceHierFast(); grh_evolution_before_eval(); }");
        else
            eval.emplace_back("if (grh_evolution_.needsPreSnapshot()) [[unlikely]] grh_evolution_before_eval();");
    }
    eval.emplace_back("runtime_.beginEval();");
    if (shape.activity.perfCounters) eval.emplace_back("++perf_.evalCount;");
    if (primary) {
        Code entry;
        // The stored non-clock ports still hold the previous evaluation's
        // inputs, even if the host has already written the next input image.
        if (model.deferNegedge) entry.emplace_back("flush_negedge();");
        entry.emplace_back("const bool clock_only = !need_event_ && (" + primary->port +
                           " != " + primary->cell + ") && (" + primary->unchanged + ");");
        entry.emplace_back("if (clock_only) {");
        entry.emplace_back("    " + primary->cell + " = " + primary->port + ";");
        if (model.deferNegedge)
            entry.emplace_back("    if (!" + primary->port + ") { deferred_negedge_ = true; return; }");
        entry.emplace_back("}");
        entry.emplace_back("eval_step(clock_only);");
        addFunction(model.functions, "void", "eval", "", std::move(entry), true);
        if (model.simThreads > 1)
            eval.emplace_back("if (!clock_only) { mt_pool_.quiesceHierFast(); p_input(); }");
        else
            eval.emplace_back("if (!clock_only) p_input();");
        eval.emplace_back("const bool level = " + primary->cell + " != 0;");
        std::string fire = "if (clock_only) {\n" + primary->history + primary->rising + " = level;\n";
        if (!primary->falling.empty()) fire += primary->falling + " = !level;\n";
        eval.emplace_back(fire + "}");
    } else {
        if (model.simThreads > 1) eval.emplace_back("mt_pool_.quiesceHierFast();");
        eval.emplace_back("p_input();");
    }
    if (skipIdleResample) eval.emplace_back("bool prev_again = true;");
    eval.emplace_back("for (std::size_t round = 0; round < " + std::to_string(options.maxEvalRounds) + "; ++round) {");
    if (shape.activity.perfCounters) {
        eval.emplace_back("    perf_.round1Count += round == 0;");
        eval.emplace_back("    perf_.round2Count += round == 1;");
        eval.emplace_back("    ++perf_.totalRoundCount;");
    }
    if (shape.activity.eventTwoLayer) {
        if (primary)
            eval.emplace_back(primary->falling.empty() ?
                "    bool has_event = clock_only && round == 0 && level;" :
                "    bool has_event = clock_only && round == 0;");
        else eval.emplace_back("    bool has_event = false;");
        eval.insert(eval.end(), {
            "    if (need_event_) {",
            "        need_event_ = false;",
        });
        if (model.simThreads > 1)
            eval.emplace_back("        mt_pool_.quiesceHierFast();");
        eval.emplace_back("        has_event = p_event();");
        if (model.hasStateShadows && shape.activity.transfers &&
            shape.activity.transfers->shadowPlan.eventWritesShadowed) {
            eval.emplace_back("        sync_shadows();");
        }
        eval.emplace_back("    }");
        if (model.parallelNba || hasHierLocalNba(model, shape)) {
            eval.emplace_back("    nba_committed_ = false;");
            if (model.parallelNba && isSparseCommitActive(model, shape))
                eval.emplace_back("    commit_state_ = CommitState::Legacy;");
        }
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
        if (model.stateCut && trackTopActive) eval.emplace_back("    may_have_top_active_ = again;");
        eval.emplace_back("    if (!again && !need_event_) {");
    } else {
        eval.insert(eval.end(), {
            "    p_event();",
        });
        if (model.hasStateShadows && shape.activity.transfers &&
            shape.activity.transfers->shadowPlan.eventWritesShadowed) {
            eval.emplace_back("    sync_shadows();");
        }
        eval.insert(eval.end(), {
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
    if (model.evolution) {
        if (model.simThreads > 1)
            eval.push_back("        if (grh_evolution_.wantsPostSample()) [[unlikely]] { mt_pool_.quiesceHierFast(); grh_evolution_after_eval(); }");
        else
            eval.push_back("        if (grh_evolution_.wantsPostSample()) [[unlikely]] grh_evolution_after_eval();");
        eval.push_back("        if (grh_evolution_.active()) [[unlikely]] grh_evolution_.finishEval();");
    }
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
    if (primary)
        addFunction(model.functions, "void", "eval_step", "bool clock_only", std::move(eval));
    else
        addFunction(model.functions, "void", "eval", "", std::move(eval), true);

    // Descriptor rows retain per-state provenance and share one initializer.
    auto dump = takeCode(shape.dumpState, model.provenanceGraph);
    if (model.waveform) {
        addFunction(model.functions, "void", "visitStates", "std::FILE* stream, grh_runtime::Waveform* wave",
                    std::move(dump), false, " const");
        dump = {"visitStates(stream, nullptr);"};
    }
    if (model.simThreads > 1) dump.insert(dump.begin(), "mt_pool_.quiesceHierFast();");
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
        Code open{"grh_waveform_.reset();", "if (!enabled) return;"};
        if (model.simThreads > 1) open.emplace_back("mt_pool_.quiesceHierFast();");
        open.emplace_back("auto wave = std::make_unique<grh_runtime::Waveform>(path, \"" +
                          model.fileStem.substr(filePrefix.size()) + "\", options);");
        for (auto& line : shape.waveformPorts) open.emplace_back(std::move(line));
        open.emplace_back("visitStates(nullptr, wave.get());");
        open.emplace_back("grh_waveform_ = std::move(wave);");
        addFunction(model.functions, "void", "configure_waveform", "bool enabled, const char* path",
                    {"configure_waveform(enabled, path, {});"}, true, "", "enabled, path");
        addFunction(model.functions, "void", "configure_waveform",
                    "bool enabled, const char* path, const grh_runtime::WaveformOptions& options",
                    std::move(open), true, "", "enabled, path, options");
        addFunction(model.functions, "bool", "waveform_enabled", "",
                    {"return bool(grh_waveform_);"}, true, " const");
        addFunction(model.functions, "void", "dump_waveform", "std::uint64_t time",
                    model.simThreads > 1
                        ? Code{"if (grh_waveform_) { mt_pool_.quiesceHierFast(); grh_waveform_->dump(time); }"}
                        : Code{"if (grh_waveform_) grh_waveform_->dump(time);"},
                    true, "", "time");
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
std::size_t orderByteFunctions(Skeleton& model, std::size_t threads)
{
    auto& functions = model.functions;
    std::unordered_map<std::string_view, std::size_t> names;
    names.reserve(functions.size());
    for (std::size_t i = 0; i < functions.size(); ++i) names.emplace(functions[i].name, i);
    // Retain call order and multiplicity for both traversal and caller counts.
    std::vector<std::vector<std::size_t>> nodeCalls(functions.size());
    simplify::parallelFor(functions.size(), threads, [&](std::size_t i) {
        for (const auto& statement : functions[i].statements) {
            if (statement.code.find("compute_node_") == std::string::npos) continue;
            visitModelCalls(statement.code, [&](std::size_t, std::string_view child) {
                if (!child.starts_with("compute_node_")) return;
                const auto it = names.find(child);
                if (it != names.end()) nodeCalls[i].push_back(it->second);
            });
        }
    });
    std::vector<std::size_t> order;
    order.reserve(functions.size());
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
        if (prefix == "compute_node_") {
            for (const auto child : nodeCalls[it->second])
                self(self, functions[child].name, prefix);
            return;
        }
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
    std::unordered_map<std::string_view, std::size_t> entries;
    if (model.cacheGroups == 2 && !model.stateCut && !model.dynamicCounts && !model.sampleState) {
        for (std::size_t index = 0; index < functions.size(); ++index) {
            const auto& task = functions[index];
            if (!task.name.starts_with("p_compute_event_fast_task_") || !task.cacheGroup) continue;
            for (const auto& statement : task.statements) {
                if (statement.code.find("p_compute_batch_") == std::string::npos) continue;
                visitModelCalls(statement.code, [&](std::size_t, std::string_view child) {
                    if (seen[index] || !child.starts_with("p_compute_batch_")) return;
                    const auto found = names.find(child);
                    if (found != names.end() && functions[found->second].cacheGroup == task.cacheGroup)
                        seen[index] = entries.emplace(found->first, index).second;
                });
                if (seen[index]) break;
            }
        }
    }
    tree(tree, "p_compute_event", "p_compute_event_");
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const auto& function = functions[i];
        if (!function.name.starts_with("p_compute_batch_")) continue;
        if (const auto entry = entries.find(function.name); entry != entries.end())
            order.push_back(entry->second);
        tree(tree, function.name, "compute_shared_");
        // Batches are ordered by home lane. Keep their outlined hot callees
        // on the same instruction stream, leaving cold frames for the suffix.
        for (const auto child : nodeCalls[i])
            if (!functions[child].cold) tree(tree, functions[child].name, "compute_node_");
    }
    std::unordered_map<std::string_view, std::size_t> lastHelper;
    for (auto i = order.size(); i-- > 0;) {
        auto& function = functions[order[i]];
        if (!function.name.starts_with("compute_shared_") || function.name.find("_seg_") != std::string::npos)
            continue;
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
    for (const auto& calls : nodeCalls)
        for (const auto child : calls) ++callers[child];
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
    std::stable_partition(order.begin() + coldBegin, order.end(), [&](auto i) { return !functions[i].cold; });
    if (model.stateCut || model.cacheGroups > 1) {
        const auto group = [&](auto i) { return functions[i].cacheGroup; };
        std::ranges::stable_sort(std::span(order).first(coldBegin), {}, group);
        std::ranges::stable_sort(std::span(order).subspan(coldBegin), {}, group);
    }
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
            body.insert(body.begin(), model.simThreads > 1
                ? "if (grh_sample_.first()) { mt_pool_.quiesceHierFast(); p_sample_baseline(); }"
                : "if (grh_sample_.first()) p_sample_baseline();");
            if (model.simThreads > 1) {
                body.insert(std::ranges::find(body, "        runtime_.endEval();", &ModelStatement::code),
                            {"        mt_pool_.quiesceHierFast();", "        p_sample_final();", "        grh_sample_.end();"});
            } else {
                body.insert(std::ranges::find(body, "        runtime_.endEval();", &ModelStatement::code),
                            {"        p_sample_final();", "        grh_sample_.end();"});
            }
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
    const auto dst = "active_[" + std::to_string(byteIndex(slot)) + "]";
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
        const auto first = std::countr_zero(remaining);
        const auto shift = first & ~7;
        const auto byte = target.word * 8 + shift / 8;
        const auto destination = target.word * activityWordBits + first;
        const auto part = activity.byteIndex(destination);
        const auto owned = activity.taskBytes.empty() ? 255U : activity.taskBytes.at(part).mask;
        remaining &= ~(std::uint64_t{owned} << shift);
        const auto bits = static_cast<std::uint8_t>((target.mask >> shift) & owned);
        const auto backward = static_cast<std::uint8_t>((target.backward >> shift) & owned);
        auto later = byte == publisherSlot / 8 ?
            static_cast<std::uint8_t>(0xffU << (publisherSlot % 8 + 1)) : 0;
        if (later && activity.parallel && publisherSlot != partition::noNode)
            later &= (1U << std::min<std::size_t>(8, activity.taskEnd[publisherSlot] - byte * 8)) - 1U;
        const auto active = "active_[" + std::to_string(part) + "]";
        if (!code.empty()) code += "\n";
        std::string value;
        if (source == ByteSource::Word)
            value = "static_cast<std::uint8_t>((" + std::string(mask) + ") >> " + std::to_string(shift) + ")";
        else if (source == ByteSource::Accumulator)
            value = mask;
        else
            value = byteBits(bits, source == ByteSource::Change ? mask : std::string_view{});
        if (owned != 255 && (source == ByteSource::Word || source == ByteSource::Accumulator))
            value += " & " + std::to_string(owned) + "U";
        if (bits & later) {
            const auto local = "eligibleByte & " + std::to_string(later) + "U";
            code += "pendingByte |= " + value + " & " + local + ";\n";
            value += " & ~(" + local + ")";
        }
        const bool local = activity.parallel && publisherSlot != partition::noNode &&
                           (activity.orderedByte.at(byte) ||
                            (activity.taskEnd[destination] == activity.taskEnd[publisherSlot] &&
                             (!activity.taskBytes.empty() || (byte + 1) * 8 <= activity.taskEnd[publisherSlot])));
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

std::string ActivityPlan::publishFiltered(const BitFilter& filter, WordMask target, std::size_t slot,
                                          std::span<const WordMask> aggregates, std::string_view frame) const
{
    auto full = target.mask;
    std::string bits;
    std::map<int, std::uint64_t> shifts;
    for (const auto& group : filter.groups) {
        if (group.word != target.word) continue;
        const auto readers = group.readers & target.mask;
        full &= ~readers;
        if (!readers || !group.used) continue;
        if (!filter.limbs && std::has_single_bit(readers) && std::has_single_bit(group.used)) {
            shifts[std::countr_zero(readers) - std::countr_zero(group.used)] |= readers;
            continue;
        }
        std::string test;
        if (filter.limbs) {
            for (auto limbs = group.used; limbs; limbs &= limbs - 1) {
                if (!test.empty()) test += " | ";
                test += "static_cast<std::uint64_t>(grh_diff >> " +
                    std::to_string(64 * std::countr_zero(limbs)) + ")";
            }
        } else {
            test = "grh_diff & " + wordMask(group.used);
        }
        if (!bits.empty()) bits += " | ";
        bits += "((" + test + ") ? " + wordMask(readers) + " : 0ULL)";
    }
    for (const auto& [shift, readers] : shifts) {
        if (!bits.empty()) bits += " | ";
        bits += "((static_cast<std::uint64_t>(grh_diff)";
        if (shift > 0) bits += " << " + std::to_string(shift);
        if (shift < 0) bits += " >> " + std::to_string(-shift);
        bits += ") & " + wordMask(readers) + ")";
    }
    if (full) {
        if (!bits.empty()) bits += " | ";
        bits += "(grh_diff ? " + wordMask(full) + " : 0ULL)";
    }
    if (bits.empty()) return {};
    const auto merged = std::ranges::find(aggregates, target.word, &WordMask::word);
    if (merged != aggregates.end()) {
        if (byteAccumulator(*merged))
            bits = "static_cast<std::uint8_t>((" + bits + ") >> " +
                   std::to_string(std::countr_zero(merged->mask) & ~7) + ")";
        return accumulate(slot, target.word, bits, frame);
    }
    return markComputeActive(target, "(" + bits + ")", slot) + "\n";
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
    for (const auto& rawWord : target.words) {
        const auto word = effectiveWordMask(rawWord);
        if (!word.mask) continue;
        result += markComputeActive({word.word, word.mask, 0}, {}, partition::noNode) + "\n";
    }
    return result;
}

std::string ActivityPlan::valueTableChanged(std::size_t row, std::size_t publisherSlot) const
{
    if (!fallbackHasLiveConsumers(row)) return {};
    const auto& table = valueFallbacks.at(row);
    std::string result;
    auto local = table.words.size();
    if (byteDispatch() && publisherSlot != partition::noNode) {
        const auto word = publisherSlot / activityWordBits;
        const auto it = std::ranges::lower_bound(table.words, word, {}, &WordMask::word);
        if (it != table.words.end() && it->word == word) {
            const auto eff = effectiveWordMask(*it);
            if (eff.mask) result = publishBytes(*this, eff, {}, publisherSlot, ByteSource::Constant) + "\n";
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
    if (row.tableBegin != partition::noNode && (!leafReaders.contains(write) || leafTableOffsets.contains(write))) {
        if (gsimByteDispatch && !dynamicCounts && writerSlot != partition::noNode) {
            const auto it = std::ranges::lower_bound(masks, writerWord, {}, &StateWordMask::word);
            if (it != masks.end() && it->word == writerWord) {
                const auto local = stateMask(*it, writerSlot);
                result += publishBytes(*this, local, {}, writerSlot, ByteSource::Constant) + "\n";
            }
        }
        const bool leaf = leafTableOffsets.contains(write);
        const auto change = plan::planStateTableChange(*this, state, writerSlot, leaf ? write : core::OperationId{});
        const auto offset = leaf ? leafTableOffsets.at(write) : row.tableBegin;
        const auto begin = std::to_string(offset);
        const auto end = std::to_string(offset + masks.size() * 2);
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
        if (write && writerSlot != partition::noNode && stateFilters.contains(state)) {
            result += publishFiltered(stateFilters.at(state), word, writerSlot, aggregatedWords, frame);
            continue;
        }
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
    model.guarded = shape.guarded;
    model.randomInit = shape.randomInit;
    model.packedLogic = shape.packedLogic;
    model.logicDpi = shape.logicDpi;
    model.className = std::move(shape.className);
    model.fileStem = std::move(shape.fileStem);
    model.publicMembers = std::move(shape.publicMembers);
    model.privateMembers = std::move(shape.members);
    if (!shape.bank.empty()) {
        for (auto& field : model.privateMembers)
            if (field.ends_with("> grh_state_0{};") || field.ends_with("> grh_storage_0{};"))
                field.insert(0, "alignas(64) ");
    }
    model.snapshot = core::generationFlag("snapshot");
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
        for (const auto& field : model.privateMembers) {
            const auto name = fieldName(field);
            if (name.starts_with("grh_shadow_")) continue;
            model.snapshotFields.push_back(name);
        }
        if (shape.activity.perfCounters) model.snapshotFields.push_back("perf_");
        if (options.dynamicCounts) {
            for (const auto name : {"exec", "changed", "attempts", "transitions", "scanned_words",
                                    "nonempty_words", "eligible_words", "event_blocks", "event_total"})
                model.snapshotFields.push_back(std::string("grh_count_") + name + "_");
        }
        if (shape.sampling)
            throw std::invalid_argument("GRHSIM snapshot cannot be combined with state sampling");
    }
    if (model.randomInit)
        model.publicMembers.emplace_back("void init(std::uint64_t seed);");
    model.privateMembers.insert(model.privateMembers.begin(), model.className + "& model_;");
    model.declarations = std::move(shape.declarations);
    model.maxNativeWidth = shape.maxNativeWidth;
    model.dynamicCounts = options.dynamicCounts;
    model.eventTwoLayer = shape.activity.eventTwoLayer;
    model.simThreads = schedule.simThreads;
    model.cacheGroups = schedule.cacheGroups;
    model.stateCut = schedule.stateCut != nullptr;
    model.hierStateCut = schedule.stateCut && schedule.stateCut->hierarchical;
    model.hasStateShadows = model.hierStateCut && shape.activity.transfers &&
                            !shape.activity.transfers->shadowPlan.copies.empty();
    if (model.hierStateCut) {
        model.hierIslands = schedule.stateCut->islandCount;
        model.hierIslandLanes = schedule.stateCut->lanesPerIsland;
    }
    model.nbaAllRegisters = std::ranges::all_of(schedule.states, [&](const auto& state) {
        return state.nba.empty() || graph.opKind(state.declaration) == dialect::grh::op::registerDecl;
    });
    if (model.stateCut)
        for (auto& member : model.privateMembers)
            if (member.starts_with("std::array<")) member.insert(0, "alignas(64) ");
    model.sampleState = shape.sampling.has_value();
    model.backdoor = std::move(shape.backdoor);
    model.evolution = std::move(shape.evolution);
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
