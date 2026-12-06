#include "transform/grhsim-stage3/skeleton.hpp"

#include "core/attributes.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-stage1/stage1.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <unordered_set>

namespace wolvrix::lib::transform::stage3 {
namespace {

using Strings = std::vector<std::string>;

void addFunction(std::vector<ModelFunction>& functions, std::string result, std::string name,
                 std::string parameters, Strings statements, bool isPublic = false,
                 std::string qualifiers = {}, std::string arguments = {})
{
    functions.push_back({std::move(result), std::move(name), std::move(parameters),
                         std::move(qualifiers), std::move(statements), isPublic,
                         std::move(arguments)});
}

void appendFunctions(std::vector<ModelFunction>& result, std::vector<ModelFunction> batch)
{
    result.insert(result.end(), std::make_move_iterator(batch.begin()),
                  std::make_move_iterator(batch.end()));
}

Strings takeCode(std::vector<Statement>& statements)
{
    Strings code;
    code.reserve(statements.size());
    for (auto& statement : statements)
        code.push_back(std::move(statement.code));
    statements = {};
    return code;
}

// Split only between atomic shape statements. The leaf helpers retain the
// surrounding phase's arguments and never share automatic variables.
Strings splitBody(std::vector<ModelFunction>& functions, const std::string& name,
                  std::string_view parameters, std::string_view arguments,
                  std::string_view qualifiers, Strings body, std::size_t maxOps)
{
    std::size_t depth = 0;
    auto limit = maxOps;
    while (body.size() > limit) {
        Strings calls;
        for (std::size_t offset = 0; offset < body.size(); offset += limit) {
            const auto count = std::min(limit, body.size() - offset);
            const auto helper = name + "_batch_" + std::to_string(depth) + "_" +
                                std::to_string(calls.size());
            const auto first = body.begin() + offset;
            Strings fragment(std::make_move_iterator(first), std::make_move_iterator(first + count));
            addFunction(functions, "void", helper, std::string(parameters), std::move(fragment),
                        false, std::string(qualifiers));
            calls.push_back(helper + "(" + std::string(arguments) + ");");
        }
        body = std::move(calls);
        ++depth;
        // With a one-op leaf budget the dispatcher still needs two children.
        limit = std::max<std::size_t>(2, maxOps);
    }
    return body;
}

void addPhase(std::vector<ModelFunction>& functions, const std::string& name,
              std::vector<Statement>& statements, std::size_t maxOps,
              bool passesChanged = false, bool keepScope = false)
{
    const std::string parameters = passesChanged ? "bool& changed" : "";
    auto body = takeCode(statements);
    if (!keepScope)
        body = splitBody(functions, name, parameters, passesChanged ? "changed" : "",
                         "", std::move(body), maxOps);
    addFunction(functions, "void", name, parameters, std::move(body));
}

void addCone(std::vector<ModelFunction>& functions, const std::string& name,
             std::vector<Statement>& statements, std::span<const std::size_t> blocks,
             std::size_t maxOps)
{
    if (blocks.size() <= 1) {
        addPhase(functions, name, statements, maxOps, false, true);
        return;
    }
    Strings calls;
    std::size_t offset = 0;
    for (const auto end : blocks) {
        const auto leaf = name + "_scope_" + std::to_string(calls.size());
        Strings body;
        for (; offset < end; ++offset)
            body.push_back(std::move(statements[offset].code));
        addFunction(functions, "void", leaf, "", std::move(body));
        calls.push_back(leaf + "();");
    }
    statements = {};
    auto dispatch = splitBody(functions, name, "", "", "", std::move(calls), maxOps);
    addFunction(functions, "void", name, "", std::move(dispatch));
}

using ValueSet = std::unordered_set<core::ValueId, core::ValueIdHash>;
using OperationSet = std::unordered_set<core::OperationId, core::OperationIdHash>;

ValueSet activityReads(const core::Graph& graph, const stage2::Node& node)
{
    ValueSet reads;
    for (const auto operation : node.members) {
        const auto kind = graph.opKind(operation);
        auto operands = graph.opOperands(operation);
        if (stage2::isEvent(kind) && kind != dialect::grhsim::op::latchWritePort)
            operands = operands.subspan(1);
        if (stage2::isDelayedDisplay(graph, operation))
            operands = operands.first(1);
        reads.insert(operands.begin(), operands.end());
    }
    return reads;
}

bool observesEventPulses(const core::Graph& graph, const stage2::Schedule& schedule,
                         const OperationSet& eventOperations)
{
    ValueSet pulseValues;
    for (const auto op : schedule.cones.event) {
        if (graph.opKind(op) != dialect::grhsim::op::edgeDetect &&
            std::ranges::none_of(graph.opOperands(op), [&](const auto value) {
                return pulseValues.contains(value);
            }))
            continue;
        for (const auto result : graph.opResults(op)) {
            pulseValues.insert(result);
            for (const auto use : graph.valueUsers(result)) {
                const auto kind = graph.opKind(use.operation);
                if (use.operandIndex == 0 && stage2::isEvent(kind) && kind != dialect::grhsim::op::latchWritePort)
                    continue;
                if (eventOperations.contains(use.operation) && kind != dialect::grhsim::op::edgeDetect)
                    continue;
                return true;
            }
        }
    }
    for (const auto& port : graph.outputPorts())
        if (pulseValues.contains(port.value)) return true;
    for (const auto& port : graph.inoutPorts())
        if (pulseValues.contains(port.out) || pulseValues.contains(port.oe)) return true;
    return false;
}

std::uint64_t throughSlot(std::size_t word, std::size_t slot)
{
    if (slot == stage2::noNode || word > slot / activityWordBits) return 0;
    if (word < slot / activityWordBits) return UINT64_MAX;
    return UINT64_MAX >> (activityWordBits - 1 - slot % activityWordBits);
}

std::vector<ActivityPlan::WordMask> wordMasks(std::span<const std::size_t> slots,
                                              std::size_t publisher)
{
    std::map<std::size_t, std::uint64_t> byWord;
    for (const auto slot : slots)
        byWord[slot / activityWordBits] |= std::uint64_t{1} << (slot % activityWordBits);
    std::vector<ActivityPlan::WordMask> result;
    result.reserve(byWord.size());
    for (const auto& [word, mask] : byWord)
        result.push_back({word, mask, mask & throughSlot(word, publisher)});
    return result;
}

void countPublication(PublicationStats& stats, std::size_t forward, std::size_t backward,
                      bool resample)
{
    stats.forwardSites += forward != 0;
    stats.backwardSites += backward != 0;
    stats.forwardTargets += forward;
    stats.backwardTargets += backward;
    stats.eventResampleSites += resample;
}

void appendStateWordMasks(ActivityPlan& activity, std::size_t index, const stage2::State& state)
{
    std::map<std::size_t, ActivityPlan::StateWordMask> byWord;
    for (const auto node : state.readers) {
        const auto reader = activity.slots[node];
        auto& mask = byWord[reader / activityWordBits];
        mask.word = reader / activityWordBits;
        mask.readers |= std::uint64_t{1} << (reader % activityWordBits);
    }
    for (const auto node : state.writers) {
        const auto writer = activity.slots[node];
        auto& mask = byWord[writer / activityWordBits];
        mask.word = writer / activityWordBits;
        mask.writers |= std::uint64_t{1} << (writer % activityWordBits);
    }
    auto& row = activity.states[index];
    row = {activity.stateWords.size(), byWord.size()};
    if (row.count > inlineActivityWords) {
        row.tableBegin = activity.stateTableEntries;
        activity.stateTableEntries += 2 * row.count;
    }
    for (const auto& entry : byWord)
        activity.stateWords.push_back(entry.second);
}

std::string wordMask(std::uint64_t mask)
{
    std::array<char, 16> digits{};
    const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), mask, 16).ptr;
    return "0x" + std::string(digits.data(), end) + "ULL";
}

std::vector<std::size_t> flattenMasks(std::span<const ActivityPlan::WordMask> masks, bool backward)
{
    std::vector<std::size_t> entries;
    entries.reserve(masks.size() * (backward ? 3 : 2));
    for (const auto& mask : masks) {
        entries.push_back(mask.word);
        entries.push_back(static_cast<std::size_t>(mask.mask));
        if (backward) entries.push_back(static_cast<std::size_t>(mask.backward));
    }
    return entries;
}

void addTable(Skeleton& model, const std::string& name, std::vector<std::size_t> entries,
              std::size_t shardSize)
{
    if (entries.empty()) {
        addFunction(model.functions, "std::size_t", name, "std::size_t", {"return 0;"});
        return;
    }
    Strings shards;
    for (std::size_t begin = 0; begin < entries.size(); begin += shardSize) {
        const auto end = begin + std::min(shardSize, entries.size() - begin);
        const auto data = model.fileStem + "_" + name + "_data_" + std::to_string(shards.size());
        model.tables.push_back({data, {entries.begin() + begin, entries.begin() + end}});
        shards.push_back(data);
    }
    if (shards.size() == 1) {
        addFunction(model.functions, "std::size_t", name, "std::size_t index",
                    {"return " + shards.front() + "[index];"});
        return;
    }
    // Numeric tables can stay in separate translation units while the hot
    // lookup uses two loads, with no switch tree or leaf function call.
    Strings body{"static constexpr const std::size_t* data[] = {"};
    for (const auto& shard : shards)
        body.push_back("    " + shard + ",");
    body.push_back("};");
    body.push_back("return data[index / " + std::to_string(shardSize) +
                   "][index % " + std::to_string(shardSize) + "];");
    addFunction(model.functions, "std::size_t", name, "std::size_t index", std::move(body));
}

void addMaskRows(Skeleton& model, const std::string& name,
                 const std::vector<std::vector<std::size_t>>& rows, std::size_t shardSize)
{
    std::vector<std::size_t> offsets{0};
    std::vector<std::size_t> entries;
    offsets.reserve(rows.size() + 1);
    for (const auto& row : rows) {
        entries.insert(entries.end(), row.begin(), row.end());
        offsets.push_back(entries.size());
    }
    addTable(model, name + "_offset", std::move(offsets), shardSize);
    addTable(model, name + "_entry", std::move(entries), shardSize);
}

void addActivity(Skeleton& model, const ActivityPlan& activity, const SkeletonOptions& options)
{
    if (options.maxFunctionOps > std::numeric_limits<std::size_t>::max() / options.maxTuFunctions)
        throw std::invalid_argument("F54 translation-unit limits overflow");
    // Numeric initializer lists are cheap to compile compared with operation
    // bodies. Larger shards reduce both compiler starts and lookup metadata.
    const auto shardSize = std::max<std::size_t>(65536, options.maxFunctionOps * options.maxTuFunctions);
    model.maxTuTableEntries = shardSize;
    const auto words = activity.slots.size() / activityWordBits +
        (activity.slots.size() % activityWordBits != 0);
    model.privateMembers.push_back("std::array<std::uint64_t, " + std::to_string(words) + "> active_{};");
    if (options.dynamicCounts) {
        const auto nodes = std::to_string(activity.slots.size());
        model.privateMembers.push_back("std::array<std::uint64_t, " + nodes + "> f54_count_exec_{};");
        model.privateMembers.push_back("std::array<std::uint64_t, " + nodes + "> f54_count_changed_{};");
        model.privateMembers.push_back("std::uint64_t f54_count_attempts_{}, f54_count_transitions_{};");
        model.privateMembers.push_back(
            "static std::uint64_t dynamicCountEnv(const char* key, std::uint64_t fallback);");
        model.privateMembers.push_back("static std::string dynamicCountPath();");
        model.privateMembers.push_back("std::string f54_count_path_ = dynamicCountPath();");
        model.privateMembers.push_back(
            "std::uint64_t f54_count_offset_ = dynamicCountEnv(\"WOLVRIX_F54_COUNTS_EVAL_OFFSET\", 0);");
        model.privateMembers.push_back(
            "std::uint64_t f54_count_stride_ = dynamicCountEnv(\"WOLVRIX_F54_COUNTS_EVALS_PER_CYCLE\", 1);");
        model.privateMembers.push_back("void observeDynamicCounts();");
        model.privateMembers.push_back("void saveDynamicCounts(const char* suffix) const noexcept;");
        if (activity.preciseRoundContinuation) model.privateMembers.push_back(
            "std::uint64_t countActive(std::size_t word, std::uint64_t mask) {\n"
            "    const auto newlyActive = mask & ~active_[word];\n"
            "    f54_count_attempts_ += __builtin_popcountll(mask);\n"
            "    f54_count_transitions_ += __builtin_popcountll(newlyActive);\n"
            "    active_[word] |= mask;\n"
            "    return newlyActive;\n"
            "}");
        else model.privateMembers.push_back(
            "void countActive(std::size_t word, std::uint64_t mask) {\n"
            "    f54_count_attempts_ += __builtin_popcountll(mask);\n"
            "    f54_count_transitions_ += __builtin_popcountll(mask & ~active_[word]);\n"
            "    active_[word] |= mask;\n"
            "}");
    }
    if (activity.preciseRoundContinuation) model.privateMembers.push_back(
        "bool activateBackward(std::size_t word, std::uint64_t mask, std::uint64_t backward) {\n" +
        std::string(options.dynamicCounts
            ? "    return (countActive(word, mask) & backward) != 0;\n"
            : "    const auto previous = active_[word];\n"
              "    active_[word] = previous | mask;\n"
              "    return (mask & backward & ~previous) != 0;\n") +
        "}");
    if (activity.preciseRoundContinuation && activity.activityWordRegisters) model.privateMembers.push_back(
        "static bool activateBackwardInWord(std::uint64_t& activeWord, std::uint64_t mask, std::uint64_t backward) {\n"
        "    const auto previous = activeWord;\n"
        "    activeWord |= mask;\n"
        "    return (mask & backward & ~previous) != 0;\n"
        "}");
    model.privateMembers.push_back("void setActive(std::size_t node) { " +
        activity.markActive("node / 64", "std::uint64_t{1} << (node % 64)") + " }");
    if (!activity.valueFallbacks.empty()) {
        std::vector<std::vector<std::size_t>> rows, backwardRows;
        rows.reserve(activity.valueFallbacks.size());
        bool hasBackward = false;
        for (const auto& row : activity.valueFallbacks) {
            const auto backward = std::ranges::any_of(row, [](const auto& word) { return word.backward != 0; });
            hasBackward |= backward;
            rows.push_back(backward ? std::vector<std::size_t>{} : flattenMasks(row, false));
            backwardRows.push_back(backward ? flattenMasks(row, true) : std::vector<std::size_t>{});
        }
        addMaskRows(model, "value_readers", rows, shardSize);
        addFunction(model.functions, "void", "activateValue", "std::size_t value, std::uint64_t changedMask", {
            "const auto end = value_readers_offset(value + 1);",
            "for (auto i = value_readers_offset(value); i < end; i += 2)",
            "    " + activity.markActive("value_readers_entry(i)",
                "changedMask & static_cast<std::uint64_t>(value_readers_entry(i + 1))")
        });
        if (hasBackward) {
            addMaskRows(model, "backward_value_readers", backwardRows, shardSize);
            addFunction(model.functions, "bool", "activateBackwardValue", "std::size_t value", {
                "bool changed = false;",
                "const auto end = backward_value_readers_offset(value + 1);",
                "for (auto i = backward_value_readers_offset(value); i < end; i += 3) {",
                "    const auto word = backward_value_readers_entry(i);",
                "    const auto mask = static_cast<std::uint64_t>(backward_value_readers_entry(i + 1));",
                "    const auto backward = static_cast<std::uint64_t>(backward_value_readers_entry(i + 2));",
                "    changed |= activateBackward(word, mask, backward);",
                "}",
                "return changed;"
            });
        }
    }
    std::vector<std::size_t> stateEntries;
    stateEntries.reserve(activity.stateTableEntries);
    for (std::size_t state = 0; state < activity.states.size(); ++state) {
        const auto masks = activity.stateMasks(state);
        if (masks.size() <= inlineActivityWords) continue;
        for (const auto& mask : masks) {
            stateEntries.push_back(mask.word);
            stateEntries.push_back(static_cast<std::size_t>(mask.readers | mask.writers));
        }
    }
    if (!stateEntries.empty()) {
        addTable(model, "state_activity_entry", std::move(stateEntries), shardSize);
        addFunction(model.functions, "void", "activateState",
                    "std::size_t begin, std::size_t end, std::size_t writerWord, std::uint64_t keepMask", {
            "for (auto i = begin; i < end; i += 2) {",
            "    const auto word = state_activity_entry(i);",
            "    const auto mask = static_cast<std::uint64_t>(state_activity_entry(i + 1));",
            "    " + activity.markActive("word", "mask & (word == writerWord ? keepMask : ~std::uint64_t{0})"),
            "}"
        });
        if (activity.preciseRoundContinuation) addFunction(model.functions, "bool", "activateBackwardState",
                    "std::size_t begin, std::size_t end, std::size_t backwardEnd, "
                    "std::size_t writerWord, std::uint64_t writerBackward, std::uint64_t keepMask", {
            "bool changed = false;",
            "auto i = begin;",
            "for (; i < backwardEnd; i += 2) {",
            "    const auto word = state_activity_entry(i);",
            "    const auto mask = static_cast<std::uint64_t>(state_activity_entry(i + 1));",
            "    const bool sameWord = word == writerWord;",
            "    changed |= activateBackward(word, mask & (sameWord ? keepMask : ~std::uint64_t{0}),",
            "                                sameWord ? writerBackward : ~std::uint64_t{0});",
            "}",
            "for (; i < end; i += 2) {",
            "    const auto word = state_activity_entry(i);",
            "    const auto mask = static_cast<std::uint64_t>(state_activity_entry(i + 1));",
            "    " + activity.markActive("word", "mask & (word == writerWord ? keepMask : ~std::uint64_t{0})"),
            "}",
            "return changed;"
        });
    }
}

bool isSmallComputeNode(const Shape& shape, stage2::NodeId node, bool limitInlineBytes = false)
{
    return shape.nodeSegments.at(node).ends.empty() && shape.nodeDispatchStatements.at(node) <= 8 &&
        (limitInlineBytes || std::ranges::none_of(shape.nodes.at(node), [](const Statement& statement) {
            return !statement.additionalOperations.empty();
        }));
}

std::string computeFrame(stage2::NodeId node)
{
    return "F54Frame_" + std::to_string(node);
}

Strings takeComputeBody(std::vector<ModelFunction>& functions, Shape& shape, stage2::NodeId node,
                        bool dynamicCounts, std::size_t maxOps)
{
    Strings body;
    if (dynamicCounts) {
        body.push_back("++f54_count_exec_[" + std::to_string(node) + "];");
        body.push_back("bool f54_count_changed = false;");
    }
    auto& prologue = shape.nodePrologues.at(node);
    auto& epilogue = shape.nodeEpilogues.at(node);
    if (!prologue.empty()) body.push_back(std::move(prologue));
    auto& statements = shape.nodes.at(node);
    const auto& segments = shape.nodeSegments.at(node);
    if (segments.ends.empty()) {
        for (auto& statement : statements) body.push_back(std::move(statement.code));
    } else {
        const auto name = "compute_node_" + std::to_string(node) + "_segment";
        std::string parameters = "[[maybe_unused]] bool& changed";
        std::string arguments = "changed";
        if (shape.activity.activityWordRegisters) {
            parameters += ", [[maybe_unused]] std::uint64_t& activeWord";
            arguments += ", activeWord";
        }
        if (dynamicCounts) {
            parameters += ", [[maybe_unused]] bool& f54_count_changed";
            arguments += ", f54_count_changed";
        }
        if (!segments.fields.empty()) {
            const auto type = computeFrame(node);
            body.push_back(type + " frame;");
            parameters += ", " + type + "& frame";
            arguments += ", frame";
        }
        Strings calls;
        std::size_t begin = 0;
        for (const auto end : segments.ends) {
            const auto helper = name + "_" + std::to_string(calls.size());
            Strings code;
            code.reserve(end - begin);
            for (; begin < end; ++begin)
                code.push_back(std::move(statements[begin].code));
            addFunction(functions, "[[gnu::noinline]] void", helper, parameters, std::move(code));
            calls.push_back(helper + "(" + arguments + ");");
        }
        calls = splitBody(functions, name, parameters, arguments, "", std::move(calls), maxOps);
        body.insert(body.end(), std::make_move_iterator(calls.begin()), std::make_move_iterator(calls.end()));
    }
    statements = {};
    if (!epilogue.empty()) body.push_back(std::move(epilogue));
    if (dynamicCounts)
        body.push_back("f54_count_changed_[" + std::to_string(node) + "] += f54_count_changed;");
    return body;
}

bool fitsInlineLimits(const Strings& body, std::size_t& inlineBytes, bool inlineLimits)
{
    if (!inlineLimits) return true;
    constexpr std::size_t maxInlineBytes = 4 * 1024;
    constexpr std::size_t maxWordInlineBytes = 96 * 1024;
    const auto bytes = std::accumulate(body.begin(), body.end(), std::size_t{},
        [](std::size_t size, const std::string& statement) { return size + statement.size(); });
    if (bytes > maxInlineBytes || inlineBytes + bytes > maxWordInlineBytes) return false;
    inlineBytes += bytes;
    return true;
}

void addLegacyComputeWord(std::vector<ModelFunction>& code, std::span<const stage2::NodeId> nodes,
                          Shape& shape, const std::string& active, const std::string& name,
                          bool inlineLimits, std::size_t maxOps)
{
    Strings body{
        "while (const auto pending = " + active + " & remaining) {",
        "    const auto bit = __builtin_ctzll(pending);",
        "    const auto selected = std::uint64_t{1} << bit;",
        "    " + active + " &= ~selected;",
        // Activations at or before this slot survive for the next round.
        // Re-read active_ to observe forward activations in this word.
        "    remaining &= ~(selected | (selected - 1));"
    };
    if (shape.activity.perfCounters) body.push_back("    ++perf_.computeBatchExecCount;");
    body.push_back("    switch (bit) {");
    std::size_t inlineBytes = 0;
    for (std::size_t bit = 0; bit < nodes.size(); ++bit) {
        const auto node = nodes[bit];
        const auto small = isSmallComputeNode(shape, node, inlineLimits);
        auto local = takeComputeBody(code, shape, node, shape.activity.dynamicCounts, maxOps);
        const auto label = "    case " + std::to_string(bit) + ": ";
        if (small && fitsInlineLimits(local, inlineBytes, inlineLimits)) {
            body.push_back(label + "{");
            body.insert(body.end(), std::make_move_iterator(local.begin()), std::make_move_iterator(local.end()));
            body.push_back("        break;");
            body.push_back("    }");
        } else {
            const auto leaf = "compute_node_" + std::to_string(node);
            addFunction(code, "[[gnu::noinline]] void", leaf, "bool& changed", std::move(local));
            body.push_back(label + leaf + "(changed); break;");
        }
    }
    body.push_back("    }");
    body.push_back("}");
    addFunction(code, "void", name, "std::uint64_t remaining, bool& changed", std::move(body));
}

void addSwitchComputeWord(std::vector<ModelFunction>& code, std::span<const stage2::NodeId> nodes,
                          Shape& shape, const std::string& active, const std::string& name,
                          bool gated, bool inlineLimits, std::size_t maxOps)
{
    const auto activeAlias = "[[maybe_unused]] auto& activeWord = " + active + ";";
    Strings body{
        "bool changed = false;",
        "auto activeWord = " + (gated ? active : "pending") + ";",
        "do {",
        "    switch (__builtin_ctzll(pending)) {"
    };
    std::size_t inlineBytes = 0;
    for (std::size_t bit = 0; bit < nodes.size(); ++bit) {
        const auto node = nodes[bit];
        const auto small = isSmallComputeNode(shape, node, inlineLimits);
        auto local = takeComputeBody(code, shape, node, false, maxOps);
        const auto usesActivityTables = shape.nodeUsesActivityTables.at(node);
        const auto selected = std::uint64_t{1} << bit;
        const auto later = ~(selected | (selected - 1));
        body.push_back("    case " + std::to_string(bit) + ": {");
        body.push_back("        activeWord &= ~" + wordMask(selected) + ";");
        if (shape.activity.perfCounters) body.push_back("        ++perf_.computeBatchExecCount;");
        if (usesActivityTables) body.push_back("        " + active + " = activeWord;");

        if (small && fitsInlineLimits(local, inlineBytes, inlineLimits)) {
            if (usesActivityTables) {
                body.push_back("        {");
                body.push_back("        " + activeAlias);
            }
            body.insert(body.end(), std::make_move_iterator(local.begin()), std::make_move_iterator(local.end()));
            if (usesActivityTables) body.push_back("        }");
        } else {
            const auto leaf = "compute_node_" + std::to_string(node);
            local.insert(local.begin(), "bool changed = false;");
            if (usesActivityTables) {
                local.insert(local.begin(), activeAlias);
                local.push_back("return changed;");
                addFunction(code, "[[gnu::noinline]] bool", leaf, "", std::move(local));
                body.push_back("        changed |= " + leaf + "();");
            } else {
                local.push_back("return {activeWord, changed};");
                addFunction(code, "[[gnu::noinline]] std::pair<std::uint64_t, bool>", leaf,
                            "std::uint64_t activeWord", std::move(local));
                body.push_back("        const auto result = " + leaf + "(activeWord);");
                body.push_back("        activeWord = result.first;");
                body.push_back("        changed |= result.second;");
            }
        }
        if (usesActivityTables) body.push_back("        activeWord = " + active + ";");
        // Activations through this slot remain pending for the next round.
        body.push_back("        pending = " + (later == 0 ? std::string("0") :
            "activeWord & " + wordMask(later) + (gated ? " & eligible" : "")) + ";");
        body.push_back("        break;");
        body.push_back("    }");
    }
    body.push_back("    default: __builtin_unreachable();");
    body.push_back("    }");
    body.push_back("} while (pending != 0);");
    body.push_back(active + " = activeWord;");
    body.push_back("return changed;");
    addFunction(code, "bool", name, gated ? "std::uint64_t pending, std::uint64_t eligible" :
                "std::uint64_t pending", std::move(body));
}

void addStraightComputeWord(std::vector<ModelFunction>& code, std::span<const stage2::NodeId> nodes,
                            Shape& shape, const std::string& active, const std::string& name,
                            bool dynamicCounts, std::size_t maxOps)
{
    // R24's 37,528 executions across about four scans of 8,543 words per
    // cycle average about one set bit per word visit. Skip empty bytes before
    // testing individual bits, and keep a bounded amount of code in each part.
    constexpr std::size_t groupBits = 8;
    constexpr std::size_t maxInlineBytes = 2 * 1024;
    constexpr std::size_t maxPartBytes = 24 * 1024;
    constexpr std::string_view parameters = "[[maybe_unused]] std::uint64_t eligible, bool& changed";
    struct Part {
        std::uint64_t mask = 0;
        std::size_t bytes = 0;
        Strings groups;
    };
    const auto appendIndented = [](std::string& out, std::string_view statement) {
        while (!statement.empty()) {
            const auto newline = statement.find('\n');
            out += "    ";
            out.append(statement.substr(0, newline));
            out += '\n';
            if (newline == std::string_view::npos) break;
            statement.remove_prefix(newline + 1);
        }
    };

    std::vector<Part> parts(1);
    const auto test = [&](std::uint64_t mask, bool gated) {
        return "if (" + active + (gated ? " & eligible & " : " & ") + wordMask(mask) + ")";
    };
    for (std::size_t groupBegin = 0; groupBegin < nodes.size(); groupBegin += groupBits) {
        const auto groupEnd = std::min(nodes.size(), groupBegin + groupBits);
        std::uint64_t groupMask = 0;
        bool groupGated = false;
        std::string groupBody;
        // Each guard reads the current word. Once a slot is passed, a
        // reactivation of that slot survives until the next scan.
        for (std::size_t bit = groupBegin; bit < groupEnd; ++bit) {
            const auto node = nodes[bit];
            const auto selected = std::uint64_t{1} << bit;
            const bool gated = shape.nodeGates.at(node) != "true";
            groupMask |= selected;
            groupGated |= gated;
            const auto small = isSmallComputeNode(shape, node);
            auto local = takeComputeBody(code, shape, node, dynamicCounts, maxOps);
            if (shape.activity.activityWordRegisters)
                local.insert(local.begin(), "[[maybe_unused]] auto& activeWord = " + active + ";");

            std::string inlineBody;
            if (small) {
                for (const auto& statement : local) appendIndented(inlineBody, statement);
            }
            std::string bitBody = test(selected, gated) + " {\n" +
                "    " + active + " &= ~" + wordMask(selected) + ";\n";
            if (shape.activity.perfCounters) bitBody += "    ++perf_.computeBatchExecCount;\n";
            if (small && inlineBody.size() <= maxInlineBytes) {
                bitBody += inlineBody;
            } else {
                const auto leaf = "compute_node_" + std::to_string(node);
                addFunction(code, "[[gnu::noinline]] void", leaf, "bool& changed", std::move(local));
                bitBody += "    " + leaf + "(changed);\n";
            }
            bitBody += '}';
            appendIndented(groupBody, bitBody);
        }
        auto group = test(groupMask, groupGated) + " {\n" + groupBody + '}';
        if (parts.back().bytes + group.size() > maxPartBytes && !parts.back().groups.empty())
            parts.emplace_back();
        auto& part = parts.back();
        part.mask |= groupMask;
        part.bytes += group.size();
        part.groups.push_back(std::move(group));
    }
    Strings body;
    if (parts.size() == 1) {
        body = std::move(parts.front().groups);
    } else {
        for (std::size_t i = 0; i < parts.size(); ++i) {
            auto& part = parts[i];
            const auto partName = name + "_part_" + std::to_string(i);
            addFunction(code, "[[gnu::noinline]] void", partName, std::string(parameters),
                        std::move(part.groups));
            body.push_back(test(part.mask, true) + "\n    " + partName + "(eligible, changed);");
        }
    }
    addFunction(code, "void", name, std::string(parameters), std::move(body));
}

void addCompute(Skeleton& model, const stage2::Schedule& schedule, Shape& shape,
                const SkeletonOptions& options, std::size_t threads)
{
    for (stage2::NodeId node = 0; node < shape.nodeSegments.size(); ++node) {
        const auto& segments = shape.nodeSegments[node];
        if (segments.fields.empty()) continue;
        auto declaration = "struct " + computeFrame(node) + " {\n";
        for (const auto& field : segments.fields) declaration += "    " + field + "\n";
        model.declarations.push_back(declaration + "};");
    }
    const auto words = schedule.compute.size() / activityWordBits +
        (schedule.compute.size() % activityWordBits != 0);
    std::vector<std::vector<ModelFunction>> code(words);
    Strings dispatch(words);
    const bool localActivity = options.dispatch == ComputeDispatch::Switch && shape.activity.activityWordRegisters;
    stage1::parallelFor(words, threads, [&](std::size_t word) {
        const auto begin = word * activityWordBits;
        const auto count = std::min(activityWordBits, schedule.compute.size() - begin);
        const auto nodes = std::span(schedule.compute).subspan(begin, count);
        const auto active = "active_[" + std::to_string(word) + "]";
        const auto name = "compute_word_" + std::to_string(word);
        std::map<std::string, std::uint64_t> masks;
        for (std::size_t bit = 0; bit < nodes.size(); ++bit)
            masks[shape.nodeGates.at(nodes[bit])] |= std::uint64_t{1} << bit;
        std::string eligible;
        for (const auto& [gate, mask] : masks) {
            if (!eligible.empty()) eligible += " | ";
            eligible += gate == "true" ? wordMask(mask) : "((" + gate + ") ? " + wordMask(mask) + " : 0ULL)";
        }
        if (localActivity) {
            const bool gated = nodes.size() != activityWordBits || masks.size() != 1 || !masks.contains("true");
            addSwitchComputeWord(code[word], nodes, shape, active, name, gated, options.inlineLimits,
                                 options.maxFunctionOps);
            dispatch[word] = gated
                ? "if (const auto eligible = " + eligible + "; const auto pending = " + active + " & eligible)\n"
                  "    changed |= " + name + "(pending, eligible);"
                : "if (const auto pending = " + active + ")\n    changed |= " + name + "(pending);";
        } else {
            if (options.dispatch == ComputeDispatch::Straight)
                addStraightComputeWord(code[word], nodes, shape, active, name, options.dynamicCounts,
                                       options.maxFunctionOps);
            else
                addLegacyComputeWord(code[word], nodes, shape, active, name,
                                     options.inlineLimits && !options.dynamicCounts, options.maxFunctionOps);
            dispatch[word] = "if (const auto eligible = " + eligible + "; " + active + " & eligible)\n"
                             "    " + name + "(eligible, changed);";
        }
    });
    for (auto& batch : code)
        appendFunctions(model.functions, std::move(batch));
    auto body = splitBody(model.functions, "p_compute", "bool& changed", "changed", "",
                          std::move(dispatch), options.maxFunctionOps);
    body.insert(body.begin(), "bool changed = false;");
    body.push_back("return changed;");
    addFunction(model.functions, "bool", "p_compute", "", std::move(body));
}

void addNba(Skeleton& model, Shape& shape, const SkeletonOptions& options,
            std::size_t threads)
{
    std::vector<std::vector<ModelFunction>> code(shape.nba.size());
    stage1::parallelFor(shape.nba.size(), threads, [&](std::size_t i) {
        if (shape.nba[i].empty()) return;
        addPhase(code[i], "nba_state_" + std::to_string(i), shape.nba[i],
                 options.maxFunctionOps, true);
    });
    Strings dispatch;
    for (std::size_t i = 0; i < code.size(); ++i) {
        if (code[i].empty()) continue;
        dispatch.push_back("nba_state_" + std::to_string(i) + "(changed);");
        appendFunctions(model.functions, std::move(code[i]));
    }
    auto body = splitBody(model.functions, "p_nba", "bool& changed", "changed", "",
                          std::move(dispatch), options.maxFunctionOps);
    body.insert(body.begin(), "bool changed = false;");
    body.push_back("return changed;");
    addFunction(model.functions, "bool", "p_nba", "", std::move(body));
}

void addFixedPoints(Skeleton& model, Shape& shape, const SkeletonOptions& options,
                    std::size_t threads)
{
    std::vector<std::vector<ModelFunction>> code(shape.fixedPoints.size());
    stage1::parallelFor(shape.fixedPoints.size(), threads, [&](std::size_t i) {
        auto& fix = shape.fixedPoints[i];
        const auto iteration = fix.name + "_iteration";
        addPhase(code[i], iteration, fix.body, options.maxFunctionOps, true);
        addFunction(code[i], "void", fix.name, "", {
            "f54_runtime::fixedPoint(" + std::to_string(options.maxFixedPointRounds) + ", " +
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
    constexpr std::string_view filePrefix = "grhsim_";
    model.privateMembers.push_back("f54_runtime::Runtime runtime_{\"" +
                                   model.fileStem.substr(filePrefix.size()) + "\"};");
    addPhase(model.functions, "initialize_storage", shape.initialize, options.maxFunctionOps);
    Strings init{
        "runtime_.reset();",
        "active_.fill(~std::uint64_t{0});",
        "initialize_storage();"
    };
    if (shape.activity.perfCounters) init.insert(init.begin() + 1, "perf_ = {};");
    if (options.dynamicCounts) {
        init.push_back("f54_count_exec_.fill(0);");
        init.push_back("f54_count_changed_.fill(0);");
        init.push_back("f54_count_attempts_ = f54_count_transitions_ = 0;");
    }
    addFunction(model.functions, "void", "init", "", std::move(init), true);
    Strings eval{
        "runtime_.beginEval();",
        "p_input();",
        "for (std::size_t round = 0; round < " + std::to_string(options.maxEvalRounds) + "; ++round) {",
        "    p_event();",
        shape.activity.preciseRoundContinuation ? "    const bool computeAgain = p_compute();" :
                                                  "    const bool computeChanged = p_compute();",
        "    const bool nbaChanged = p_nba();",
        shape.activity.preciseRoundContinuation ? "    if (!computeAgain && !nbaChanged) {" :
                                                  "    if (!computeChanged && !nbaChanged) {",
    };
    if (!model.activityDrivenOutputs || !shape.output.empty())
        eval.push_back("        p_output();");
    if (!model.activityDrivenOutputs || !shape.afterOutput.empty())
        eval.push_back("        p_output_effects();");
    eval.insert(eval.end(), {
        "        runtime_.endEval();",
        "        return;",
        "    }",
        "}",
        "throw std::runtime_error(\"F54 event schedule did not converge\");"
    });
    if (shape.activity.perfCounters) {
        eval.insert(eval.begin() + 1, "++perf_.evalCount;");
        eval.insert(eval.begin() + 4, {"    perf_.round1Count += round == 0;",
                                      "    perf_.round2Count += round == 1;",
                                      "    ++perf_.totalRoundCount;"});
    }
    if (options.dynamicCounts)
        eval.insert(std::ranges::find(eval, "        return;"), "        observeDynamicCounts();");
    addFunction(model.functions, "void", "eval", "", std::move(eval), true);

    auto dump = splitBody(model.functions, "dumpState", "std::FILE* stream", "stream", " const",
                          takeCode(shape.dumpState), options.maxFunctionOps);
    dump.insert(dump.begin(), "if (!stream) return;");
    addFunction(model.functions, "void", "dumpState", "std::FILE* stream", std::move(dump), true, " const", "stream");
    addFunction(model.functions, model.className + "::PerfCounters", "perf_counters", "",
                {shape.activity.perfCounters ? "return perf_;" : "return {};"}, true, " const");
    addFunction(model.functions, "void", "set_runtime_profile_enabled", "bool enabled",
                {"if (enabled) throw std::logic_error(\"F54 runtime profiling is unsupported\");"}, true, "", "enabled");
    addFunction(model.functions, "void", "dump_runtime_profile", "", {}, true, " const");
    addFunction(model.functions, "void", "configure_waveform", "bool enabled",
                {"configure_waveform(enabled, nullptr);"}, true, "", "enabled");
    addFunction(model.functions, "void", "configure_waveform", "bool enabled, const char* path",
                {"if (enabled) throw std::logic_error(\"F54 waveform capture is unsupported\");"}, true, "", "enabled, path");
    addFunction(model.functions, "bool", "waveform_enabled", "", {"return false;"}, true, " const");
}

} // namespace

std::string ActivityPlan::markActive(std::string_view word, std::string_view mask) const
{
    if (dynamicCounts) return "countActive(" + std::string(word) + ", " + std::string(mask) + ");";
    return "active_[" + std::string(word) + "] |= " + std::string(mask) + ";";
}

std::string ActivityPlan::markComputeActive(std::size_t word, std::string_view mask,
                                            std::uint64_t backward, std::size_t publisherWord) const
{
    const auto index = std::to_string(word);
    if (word == publisherWord && activityWordRegisters) {
        if (backward == 0) return "activeWord |= " + std::string(mask) + ";";
        return "changed |= activateBackwardInWord(activeWord, " + std::string(mask) +
               ", " + wordMask(backward) + ");";
    }
    if (backward == 0) return markActive(index, mask);
    return "changed |= activateBackward(" + index + ", " + std::string(mask) +
           ", " + wordMask(backward) + ");";
}

std::string ActivityPlan::valueChanged(std::size_t boundary) const
{
    const auto& target = values.at(boundary);
    if (target.fallback != stage2::noNode)
        return valueTableChanged(target.fallback);
    std::string result;
    for (const auto& word : target.words)
        result += markActive(std::to_string(word.word), "(~std::uint64_t{0}) & " + wordMask(word.mask)) + "\n";
    return result;
}

std::string ActivityPlan::valueTableChanged(std::size_t row) const
{
    if (std::ranges::any_of(valueFallbacks.at(row), [](const auto& word) { return word.backward != 0; }))
        return "changed |= activateBackwardValue(" + std::to_string(row) + ");\n";
    return "activateValue(" + std::to_string(row) + ", ~std::uint64_t{0});\n";
}

std::span<const ActivityPlan::WordMask> ActivityPlan::valueMasks(std::size_t boundary) const
{
    const auto& row = values.at(boundary);
    if (row.fallback != stage2::noNode)
        return valueFallbacks.at(row.fallback);
    return row.words;
}

std::span<const ActivityPlan::StateWordMask> ActivityPlan::stateMasks(std::size_t state) const
{
    const auto& row = states.at(state);
    return std::span(stateWords).subspan(row.begin, row.count);
}

ActivityPlan::WordMask ActivityPlan::stateMask(const StateWordMask& word, std::size_t writerSlot) const
{
    auto writers = word.writers;
    if (writerSlot != stage2::noNode && word.word == writerSlot / activityWordBits)
        writers &= ~(std::uint64_t{1} << (writerSlot % activityWordBits));
    const auto mask = word.readers | writers;
    return {word.word, mask, mask & throughSlot(word.word, writerSlot)};
}

std::string ActivityPlan::stateChanged(std::size_t state, std::size_t writerSlot) const
{
    const auto& row = states.at(state);
    const auto writerWord = writerSlot == stage2::noNode ? stage2::noNode : writerSlot / activityWordBits;
    const auto masks = stateMasks(state);
    std::string result;
    if (preciseRoundContinuation && (writerSlot == stage2::noNode || row.eventResample || observableEventPulses))
        result = "changed = true;\n";
    if (row.tableBegin != stage2::noNode) {
        std::uint64_t keepMask = UINT64_MAX;
        const auto writer = std::ranges::lower_bound(masks, writerWord, {}, &StateWordMask::word);
        const auto inWriterWord = writer != masks.end() && writer->word == writerWord;
        if (inWriterWord) {
            // Writers can also read their own state. Keep that reader bit.
            keepMask = ~(std::uint64_t{1} << (writerSlot % activityWordBits)) | writer->readers;
        }
        const auto begin = std::to_string(row.tableBegin);
        const auto end = std::to_string(row.tableBegin + row.count * 2);
        const auto slot = writerWord == stage2::noNode ? "~std::size_t{0}" : std::to_string(writerWord);
        const auto backward = inWriterWord ? stateMask(*writer, writerSlot).backward : 0;
        if (preciseRoundContinuation && writerSlot != stage2::noNode && (writer != masks.begin() || backward != 0)) {
            const auto backwardEnd = row.tableBegin + 2 * ((writer - masks.begin()) + (backward != 0));
            return result + "changed |= activateBackwardState(" + begin + ", " + end + ", " +
                   std::to_string(backwardEnd) + ", " + slot + ", " + wordMask(backward) +
                   ", " + wordMask(keepMask) + ");\n";
        }
        return result + "activateState(" + begin + ", " + end + ", " + slot +
                        ", " + wordMask(keepMask) + ");\n";
    }
    for (const auto& stateWord : masks) {
        const auto word = stateMask(stateWord, writerSlot);
        if (word.mask) {
            result += preciseRoundContinuation || activityWordRegisters
                ? markComputeActive(word.word, wordMask(word.mask),
                                    preciseRoundContinuation ? word.backward : 0, writerWord)
                : markActive(std::to_string(word.word), std::to_string(word.mask) + "ULL");
            result += "\n";
        }
    }
    return result;
}

ActivityPlan buildActivityPlan(const core::Graph& graph, const stage2::Schedule& schedule,
                               std::size_t threads, bool preciseRoundContinuation)
{
    ActivityPlan activity;
    activity.preciseRoundContinuation = preciseRoundContinuation;
    activity.slots.resize(schedule.nodes.size());
    for (std::size_t i = 0; i < schedule.compute.size(); ++i)
        activity.slots[schedule.compute[i]] = i;
    std::vector<ValueSet> reads(schedule.nodes.size());
    stage1::parallelFor(schedule.nodes.size(), threads, [&](std::size_t node) {
        reads[node] = activityReads(graph, schedule.nodes[node]);
    });
    const OperationSet eventOperations(schedule.cones.event.begin(), schedule.cones.event.end());
    // Imported gates use detector pulses only for gating. Hand-authored
    // checkpoints can observe a pulse as data, including its clearing on
    // the historical confirmation round after a Compute write.
    activity.observableEventPulses = preciseRoundContinuation && observesEventPulses(graph, schedule, eventOperations);
    activity.values.resize(schedule.boundaries.size());
    stage1::parallelFor(schedule.boundaries.size(), threads, [&](std::size_t i) {
        const auto& boundary = schedule.boundaries[i];
        auto& value = activity.values[i];
        value.eventResample = preciseRoundContinuation && !activity.observableEventPulses &&
                              boundary.producer != stage2::noNode && boundary.event &&
                              !eventOperations.contains(graph.valueDef(boundary.value));
        if (boundary.consumers.empty())
            return;
        const auto publisher = !preciseRoundContinuation || boundary.producer == stage2::noNode ? stage2::noNode :
                               activity.slots[boundary.producer];
        value.readsProducer = boundary.producer != stage2::noNode &&
            std::ranges::find(boundary.consumers, boundary.producer) != boundary.consumers.end();
        if (boundary.consumers.size() == 1) {
            const auto node = boundary.consumers.front();
            if (reads[node].contains(boundary.value)) {
                const auto slot = activity.slots[node];
                const auto bit = std::uint64_t{1} << (slot % activityWordBits);
                value.words.push_back({slot / activityWordBits, bit, slot <= publisher &&
                    publisher != stage2::noNode ? bit : std::uint64_t{0}});
            }
            return;
        }
        std::vector<std::size_t> targets;
        for (const auto node : boundary.consumers)
            if (reads[node].contains(boundary.value)) targets.push_back(activity.slots[node]);
        value.words = wordMasks(targets, publisher);
    });
    // Assign identical rows the same index in boundary order. Keep only the
    // indexes in the interning map so it does not duplicate the mask storage.
    std::unordered_multimap<std::size_t, std::size_t> rowIndexes;
    for (auto& value : activity.values) {
        if (value.words.size() > inlineActivityWords) {
            auto words = std::move(value.words);
            std::size_t hash = 0;
            for (const auto& word : words) {
                hash = std::rotl(hash, 7) ^ std::hash<std::size_t>{}(word.word);
                hash = std::rotl(hash, 7) ^ std::hash<std::uint64_t>{}(word.mask);
                hash = std::rotl(hash, 7) ^ std::hash<std::uint64_t>{}(word.backward);
            }
            const auto [begin, end] = rowIndexes.equal_range(hash);
            for (auto entry = begin; entry != end; ++entry) {
                if (activity.valueFallbacks[entry->second] == words) {
                    value.fallback = entry->second;
                    break;
                }
            }
            if (value.fallback == stage2::noNode) {
                value.fallback = activity.valueFallbacks.size();
                rowIndexes.emplace(hash, value.fallback);
                activity.valueFallbacks.push_back(std::move(words));
            }
        }
    }
    activity.states.resize(schedule.states.size());
    for (std::size_t i = 0; i < schedule.states.size(); ++i)
        appendStateWordMasks(activity, i, schedule.states[i]);
    if (!preciseRoundContinuation) return activity;
    std::unordered_set<core::OperationId, core::OperationIdHash> eventStates;
    for (const auto operation : schedule.cones.event)
        if (stage2::isRead(graph.opKind(operation)))
            eventStates.insert(stage2::stateDeclaration(graph, operation));
    for (std::size_t i = 0; i < schedule.states.size(); ++i)
        activity.states[i].eventResample = eventStates.contains(schedule.states[i].declaration);
    for (std::size_t i = 0; i < schedule.boundaries.size(); ++i) {
        if (schedule.boundaries[i].producer == stage2::noNode) continue;
        std::size_t forward = 0, backward = 0;
        for (const auto& word : activity.valueMasks(i)) {
            forward += std::popcount(word.mask & ~word.backward);
            backward += std::popcount(word.backward);
        }
        countPublication(activity.publications, forward, backward, activity.values[i].eventResample);
    }
    std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash> stateIndexes;
    stateIndexes.reserve(schedule.states.size());
    for (std::size_t i = 0; i < schedule.states.size(); ++i)
        stateIndexes.emplace(schedule.states[i].declaration, i);
    for (const auto node : schedule.compute) {
        for (const auto op : schedule.nodes[node].members) {
            const auto kind = graph.opKind(op);
            if (stage2::isWrite(kind)) {
                const auto state = stateIndexes.at(stage2::stateDeclaration(graph, op));
                std::size_t forward = 0, backward = 0;
                for (const auto& raw : activity.stateMasks(state)) {
                    const auto word = activity.stateMask(raw, activity.slots[node]);
                    forward += std::popcount(word.mask & ~word.backward);
                    backward += std::popcount(word.backward);
                }
                countPublication(activity.publications, forward, backward, activity.states[state].eventResample);
                activity.publications.backwardStateSites += backward != 0;
            } else if (stage2::isCall(kind) && !schedule.nodes[node].gate.empty() &&
                       (kind != dialect::grhsim::op::systemTask ||
                        core::readAttribute<std::string>(graph, op, "procKind") != "initial")) {
                countPublication(activity.publications, 0, 1, false);
                ++activity.publications.rearmSites;
            }
        }
    }
    return activity;
}

Skeleton buildSkeleton(const core::Graph&, const stage2::Schedule& schedule,
                       Shape&& shape, const SkeletonOptions& options, std::size_t threads)
{
    if (options.maxFunctionOps == 0 || options.maxTuFunctions == 0 ||
        options.maxEvalRounds == 0 || options.maxFixedPointRounds == 0)
        throw std::invalid_argument("F54 skeleton options must be positive");
    if (shape.activity.dynamicCounts != options.dynamicCounts)
        throw std::invalid_argument("F54 shape and skeleton dynamic counting options must agree");
    if (shape.activity.activityWordRegisters != (options.activityWordRegisters && !options.dynamicCounts) ||
        shape.activity.perfCounters != (!options.elidePerfCounters || options.dynamicCounts))
        throw std::invalid_argument("F54 shape and skeleton activity word and performance counter options must agree");

    Skeleton model;
    model.className = std::move(shape.className);
    model.fileStem = std::move(shape.fileStem);
    model.publicMembers = std::move(shape.publicMembers);
    model.privateMembers = std::move(shape.members);
    model.declarations = std::move(shape.declarations);
    model.maxTuFunctions = options.maxTuFunctions;
    model.maxNativeWidth = shape.maxNativeWidth;
    model.usesLargeBits = shape.usesLargeBits;
    model.dynamicCounts = options.dynamicCounts;
    model.activityDrivenOutputs = schedule.cones.activityDrivenOutputs;
    model.dispatch = options.dispatch;
    model.publications = shape.activity.publications;
    model.preciseRoundContinuation = shape.activity.preciseRoundContinuation;

    addPublicApi(model, shape, options);
    addActivity(model, shape.activity, options);
    addPhase(model.functions, "p_input", shape.input, options.maxFunctionOps);
    addCone(model.functions, "p_event", shape.event, shape.eventBlockEnds, options.maxFunctionOps);
    addCompute(model, schedule, shape, options, threads);
    addNba(model, shape, options, threads);
    if (!model.activityDrivenOutputs || !shape.output.empty())
        addCone(model.functions, "p_output", shape.output, shape.outputBlockEnds, options.maxFunctionOps);
    if (!model.activityDrivenOutputs || !shape.afterOutput.empty())
        addPhase(model.functions, "p_output_effects", shape.afterOutput, options.maxFunctionOps);
    addFixedPoints(model, shape, options, threads);
    return model;
}

} // namespace wolvrix::lib::transform::stage3
