#include "transform/grhsim-partition/shape.hpp"

#include "local-internal.hpp"
#include "core/attributes.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <ranges>
#include <charconv>
#include <cctype>

namespace wolvrix::lib::transform::partition {
namespace {

using namespace core;
using emit::ActivityPlan;
using emit::activityWordBits;
using emit::Shape;
using emit::Statement;

std::optional<std::pair<std::size_t, std::size_t>> storageCell(std::string_view name)
{
    constexpr std::string_view prefix = "grh_storage_";
    if (!name.starts_with(prefix))
        return std::nullopt;
    const auto bracket = name.find('[', prefix.size());
    if (bracket == std::string_view::npos || !name.ends_with(']'))
        return std::nullopt;
    std::size_t pool = 0;
    std::size_t cell = 0;
    const auto poolParse = std::from_chars(name.data() + prefix.size(), name.data() + bracket, pool);
    const auto cellParse = std::from_chars(name.data() + bracket + 1, name.data() + name.size() - 1, cell);
    if (poolParse.ec != std::errc{} || poolParse.ptr != name.data() + bracket ||
        cellParse.ec != std::errc{} || cellParse.ptr != name.data() + name.size() - 1)
        return std::nullopt;
    return std::pair{pool, cell};
}

void checkBoundaryStorage(const Shape& shape, const partition::Schedule& schedule,
                          std::vector<std::string>& issues)
{
    if (schedule.partitionMode != partition::PartitionMode::EventTwoLayer)
        return;
    if (shape.boundarySlots.size() != schedule.boundaries.size() ||
        shape.boundaryValues.size() != schedule.boundaries.size()) {
        issues.emplace_back("Event-two-layer boundary slots differ from the stage-two checkpoint");
        return;
    }
    std::vector<std::size_t> poolSizes;
    for (std::size_t pool = 0; ; ++pool) {
        const auto marker = " grh_storage_" + std::to_string(pool) + "{};";
        const auto declaration = std::ranges::find_if(shape.members, [&](const std::string& member) {
            return member.starts_with("std::array<") && member.ends_with(marker);
        });
        if (declaration == shape.members.end())
            break;
        const auto typeBegin = declaration->find('<') + 1;
        std::size_t depth = 1;
        std::size_t comma = std::string::npos;
        for (std::size_t i = typeBegin; i < declaration->size(); ++i) {
            if ((*declaration)[i] == '<') ++depth;
            else if ((*declaration)[i] == '>') --depth;
            else if ((*declaration)[i] == ',' && depth == 1) {
                comma = i;
                break;
            }
        }
        std::size_t size = 0;
        if (comma == std::string::npos) {
            issues.emplace_back("Event-two-layer storage pool has no cell count");
            return;
        }
        const auto countBegin = comma + 1;
        const auto poolEnd = declaration->rfind('>', declaration->find(marker));
        auto countText = std::string_view(*declaration).substr(countBegin, poolEnd - countBegin);
        while (!countText.empty() && countText.front() == ' ') countText.remove_prefix(1);
        while (!countText.empty() && countText.back() == ' ') countText.remove_suffix(1);
        const auto parsed = std::from_chars(countText.data(), countText.data() + countText.size(), size);
        if (parsed.ec != std::errc{} || parsed.ptr != countText.data() + countText.size()) {
            issues.emplace_back("Event-two-layer storage pool has an invalid cell count");
            return;
        }
        poolSizes.push_back(size);
    }
    std::unordered_set<std::string_view> slots;
    for (std::size_t i = 0; i < shape.boundarySlots.size(); ++i) {
        if (shape.boundaryValues[i] != schedule.boundaries[i].value)
            issues.emplace_back("Event-two-layer boundary value order differs from the stage-two checkpoint");
        const auto cell = storageCell(shape.boundarySlots[i]);
        if (!cell || cell->first >= poolSizes.size() || cell->second >= poolSizes[cell->first] ||
            !slots.insert(shape.boundarySlots[i]).second)
            issues.emplace_back("Event-two-layer boundary has no unique declared persistent slot for " +
                                std::to_string(schedule.boundaries[i].value.index));
    }
}

const std::string* outputSlot(const Shape& shape, ValueId value)
{
    const auto found = std::ranges::find(shape.outputValueSlots, value,
                                         &std::pair<ValueId, std::string>::first);
    return found == shape.outputValueSlots.end() ? nullptr : &found->second;
}

void checkOutputStorage(const Graph& graph, const partition::Schedule& schedule, const Shape& shape,
                        std::vector<std::string>& issues)
{
    if (schedule.partitionMode != partition::PartitionMode::EventTwoLayer)
        return;
    std::unordered_map<ValueId, std::string_view, ValueIdHash> outputSlots;
    for (const auto& [value, slot] : shape.outputValueSlots) {
        if (slot.empty() || !outputSlots.emplace(value, slot).second)
            issues.emplace_back("Event-two-layer has a duplicate or empty Output phase slot");
    }
    std::unordered_set<OperationId, OperationIdHash> outputDefinitions(
        schedule.cones.output.begin(), schedule.cones.output.end());
    std::unordered_set<ValueId, ValueIdHash> expectedValues;
    const auto import = [&](ValueId value) {
        if (!outputDefinitions.contains(graph.valueDef(value))) expectedValues.insert(value);
    };
    for (const auto& port : graph.outputPorts()) import(port.value);
    for (const auto& port : graph.inoutPorts()) {
        import(port.out);
        import(port.oe);
    }
    for (const auto operation : graph.operations())
        if (partition::isDelayedDisplay(graph, operation))
            for (const auto value : graph.opOperands(operation).subspan(2)) import(value);
    for (const auto operation : schedule.cones.output) {
        for (const auto result : graph.opResults(operation)) expectedValues.insert(result);
        for (const auto operand : graph.opOperands(operation)) import(operand);
    }
    if (expectedValues.size() != shape.outputValueSlots.size() ||
        std::ranges::any_of(expectedValues, [&](ValueId value) { return !outputSlots.contains(value); }))
        issues.emplace_back("Event-two-layer Output phase slots do not cover its definitions and imports");
    for (const auto& [value, slot] : shape.outputValueSlots) {
        if (const auto cell = storageCell(slot)) {
            const auto poolName = " grh_storage_" + std::to_string(cell->first) + "{};";
            if (std::ranges::none_of(shape.members, [&](const std::string& member) {
                    return member.ends_with(poolName);
                }))
                issues.emplace_back("Event-two-layer Output storage pool is undeclared for " +
                                    graph.valueDisplayName(value));
        } else {
            const auto declaration = slot + "{};";
            if (std::ranges::none_of(shape.output, [&](const Statement& statement) {
                    return statement.code.find(declaration) != std::string::npos;
                }))
                issues.emplace_back("Event-two-layer Output local is undeclared for " +
                                    graph.valueDisplayName(value));
        }
    }
    for (const auto operation : schedule.cones.output) {
        for (const auto value : graph.opResults(operation)) {
            const auto* slot = outputSlot(shape, value);
            if (!slot)
                issues.emplace_back("Event-two-layer Output definition has no phase slot for " +
                                    graph.valueDisplayName(value));
            for (std::size_t i = 0; i < schedule.boundaries.size() && i < shape.boundarySlots.size(); ++i)
                if (schedule.boundaries[i].value == value && slot && *slot == shape.boundarySlots[i])
                    issues.emplace_back("Event-two-layer Output definition aliases its Compute boundary slot for " +
                                        graph.valueDisplayName(value));
        }
    }
    for (const auto& port : graph.outputPorts())
        if (const auto* slot = outputSlot(shape, port.value); !slot)
            issues.emplace_back("Event-two-layer output has no Output phase source for " + port.name);
    for (const auto& port : graph.inoutPorts()) {
        for (const auto [name, value] : {std::pair{port.name + "_out", port.out},
                                         std::pair{port.name + "_oe", port.oe}})
            if (!outputSlot(shape, value))
                issues.emplace_back("Event-two-layer output has no Output phase source for " + name);
    }
    if (!schedule.cones.activityDrivenOutputs && shape.outputPorts.empty() &&
        shape.afterOutput.size() == graph.outputPorts().size() + graph.inoutPorts().size() * 2) {
        for (std::size_t i = 0; i < graph.outputPorts().size(); ++i) {
            const auto* slot = outputSlot(shape, graph.outputPorts()[i].value);
            if (slot && shape.afterOutput[i].code.find(*slot) == std::string::npos)
                issues.emplace_back("Event-two-layer port publication bypasses Output phase storage for " +
                                    graph.outputPorts()[i].name);
        }
        auto index = graph.outputPorts().size();
        for (const auto& port : graph.inoutPorts()) {
            for (const auto [name, value] : {std::pair{port.name + "_out", port.out},
                                             std::pair{port.name + "_oe", port.oe}}) {
                const auto* slot = outputSlot(shape, value);
                if (slot && shape.afterOutput[index].code.find(*slot) == std::string::npos)
                    issues.emplace_back("Event-two-layer port publication bypasses Output phase storage for " + name);
                ++index;
            }
        }
    }
    for (const auto operation : graph.operations()) {
        if (!partition::isDelayedDisplay(graph, operation))
            continue;
        const auto statement = [&]() -> const Statement* {
            for (const auto& node : shape.nodes)
                if (const auto found = std::ranges::find(node, operation, &Statement::operation);
                    found != node.end())
                    return &*found;
            return nullptr;
        }();
        if (!statement) {
            issues.emplace_back("Event-two-layer delayed display has no Compute statement");
            continue;
        }
        const auto args = graph.opOperands(operation).subspan(2);
        for (const auto value : args) {
            const auto* slot = outputSlot(shape, value);
            if (!slot || statement->code.find(*slot) == std::string::npos)
                issues.emplace_back("Event-two-layer delayed display bypasses its Output phase value " +
                                    graph.valueDisplayName(value));
        }
    }
}

void checkStatements(const Graph& graph, std::span<const OperationId> expected,
                     std::span<const Statement> shaped, std::string_view section,
                     std::vector<std::string>& issues)
{
    std::size_t index = 0;
    OperationId previous;
    const auto checkOperation = [&](OperationId operation) {
        if (index >= expected.size() || operation != expected[index]) {
            const auto expectedName = index < expected.size()
                ? graph.operationDisplayName(expected[index]) : std::string("end of section");
            issues.emplace_back(std::string(section) + " expected shape for " + expectedName +
                                ", found operation #" + std::to_string(operation.index));
            return false;
        }
        previous = operation;
        ++index;
        return true;
    };
    for (const auto& statement : shaped) {
        if (statement.code.empty())
            issues.emplace_back(std::string(section) + " contains an empty statement");
        if (statement.operation && previous != statement.operation && !checkOperation(statement.operation)) return;
        for (const auto operation : statement.additionalOperations)
            if (!checkOperation(operation)) return;
    }
    if (index < expected.size())
        issues.emplace_back(std::string(section) + " missing shape for " +
                            graph.operationDisplayName(expected[index]));
}

void checkActivity(const Graph& graph, const partition::Schedule& schedule, const ActivityPlan& activity,
                   std::size_t threads, std::vector<std::string>& issues)
{
    std::vector<std::size_t> positions(schedule.nodes.size(), partition::noNode);
    for (std::size_t slot = 0; slot < schedule.compute.size(); ++slot) {
        const auto node = schedule.compute[slot];
        if (node >= positions.size() || positions[node] != partition::noNode) {
            issues.emplace_back("Activity has no unique Compute position for every node");
            return;
        }
        positions[node] = slot;
    }
    if (schedule.compute.size() != schedule.nodes.size() || activity.slots != positions ||
        activity.values.size() != schedule.boundaries.size() ||
        activity.states.size() != schedule.states.size()) {
        issues.emplace_back("Activity rows differ from the final Compute schedule");
        return;
    }
    const auto operations = graph.operations();
    const auto maxIndex = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<std::size_t> owner(static_cast<std::size_t>(maxIndex) + 1, partition::noNode);
    for (const auto node : schedule.compute)
        for (const auto op : schedule.nodes[node].members)
            owner[op.index] = node;

    std::unordered_set<OperationId, OperationIdHash> inEvent, eventStates;
    for (const auto op : schedule.cones.event) {
        inEvent.insert(op);
        if (partition::isRead(graph.opKind(op)))
            eventStates.insert(partition::stateDeclaration(graph, op));
    }
    const auto boundaryCount = schedule.boundaries.size();
    std::vector<std::uint8_t> invalid(boundaryCount + schedule.states.size());
    simplify::parallelFor(invalid.size(), threads, [&](std::size_t i) {
        if (i < boundaryCount) {
            const auto& boundary = schedule.boundaries[i];
            const auto& row = activity.values[i];
            if (row.fallback != partition::noNode && row.fallback >= activity.valueFallbacks.size()) {
                invalid[i] = true;
                return;
            }
            const auto producer = boundary.producer == partition::noNode ? partition::noNode : positions[boundary.producer];
            const auto eventResample = !activity.observableEventPulses && producer != partition::noNode && boundary.event &&
                                       !inEvent.contains(graph.valueDef(boundary.value));
            std::map<std::size_t, ActivityPlan::WordMask> expected;
            for (const auto use : graph.valueUsers(boundary.value)) {
                const auto node = owner[use.operation.index];
                if (node == partition::noNode || node == boundary.producer) continue;
                const auto kind = graph.opKind(use.operation);
                if ((use.operandIndex == 0 && partition::isEvent(kind) && kind != dialect::grhsim::op::latchWritePort) ||
                    (use.operandIndex >= 2 && partition::isDelayedDisplay(graph, use.operation)))
                    continue;
                const auto slot = positions[node];
                const auto word = slot / activityWordBits;
                const auto bit = std::uint64_t{1} << (slot % activityWordBits);
                auto& mask = expected[word];
                mask.word = word;
                mask.mask |= bit;
                if (producer != partition::noNode && slot <= producer) mask.backward |= bit;
            }
            const auto masks = activity.valueMasks(i);
            invalid[i] = row.eventResample != eventResample || row.readsProducer ||
                !std::ranges::equal(masks, expected | std::views::values);
            return;
        }
        const auto index = i - boundaryCount;
        const auto& row = activity.states[index];
        const auto& state = schedule.states[index];
        if (row.begin > activity.stateWords.size() || row.count > activity.stateWords.size() - row.begin) {
            invalid[i] = true;
            return;
        }
        std::map<std::size_t, std::pair<std::uint64_t, std::uint64_t>> expected;
        for (const auto reader : state.readers) {
            const auto slot = positions[reader];
            expected[slot / activityWordBits].first |= std::uint64_t{1} << (slot % activityWordBits);
        }
        for (const auto writer : state.writers) {
            const auto slot = positions[writer];
            expected[slot / activityWordBits].second |= std::uint64_t{1} << (slot % activityWordBits);
        }
        const auto masks = activity.stateMasks(index);
        if (row.eventResample != eventStates.contains(state.declaration) || masks.size() != expected.size()) {
            invalid[i] = true;
            return;
        }
        auto want = expected.begin();
        for (const auto& word : masks) {
            const auto [readers, writers] = want->second;
            if (word.word != want->first || word.readers != readers || word.writers != writers) {
                invalid[i] = true;
                return;
            }
            ++want;
            for (const auto writer : state.writers) {
                const auto publisher = positions[writer];
                const auto first = word.word * activityWordBits;
                auto targets = readers | writers;
                if (publisher >= first && publisher - first < activityWordBits)
                    targets = readers | (writers & ~(std::uint64_t{1} << (publisher - first)));
                std::uint64_t backward = 0;
                if (publisher >= first) {
                    const auto count = std::min(activityWordBits, publisher - first + 1);
                    backward = targets & (UINT64_MAX >> (activityWordBits - count));
                }
                if (activity.stateMask(word, publisher) != ActivityPlan::WordMask{word.word, targets, backward}) {
                    invalid[i] = true;
                    return;
                }
            }
        }
    });
    for (std::size_t i = 0; i < invalid.size(); ++i) {
        if (!invalid[i]) continue;
        const auto name = i < boundaryCount
            ? graph.valueDisplayName(schedule.boundaries[i].value)
            : graph.operationDisplayName(schedule.states[i - boundaryCount].declaration);
        issues.emplace_back("Incorrect forward/backward activity for " + name);
    }
}

void checkDecoders(const partition::Schedule& schedule, const Shape& shape, std::vector<std::string>& issues)
{
    if (shape.decodeFamilies.size() != schedule.decodeFamilies.size()) {
        issues.emplace_back("Shape decoder family count differs from the schedule");
        return;
    }
    if (shape.decodeFamilies.empty()) return;
    std::unordered_map<ValueId, std::size_t, ValueIdHash> boundaries;
    for (const auto& family : schedule.decodeFamilies)
        for (const auto& row : family.rows)
            boundaries.emplace(row.result, partition::noNode);
    for (std::size_t i = 0; i < schedule.boundaries.size(); ++i)
        if (const auto found = boundaries.find(schedule.boundaries[i].value); found != boundaries.end())
            found->second = i;
    std::map<std::string_view, std::vector<std::pair<std::size_t, std::size_t>>> pools;
    for (std::size_t id = 0; id < shape.decodeFamilies.size(); ++id) {
        const auto& layout = shape.decodeFamilies[id];
        const auto& family = schedule.decodeFamilies[id];
        if (layout.node >= schedule.nodes.size() || schedule.nodes[layout.node].decodeFamily != id ||
            layout.input.empty() || layout.resultPool.empty() || layout.rows.size() != family.rows.size() ||
            shape.nodes[layout.node].size() != 1 || shape.nodeDispatchStatements[layout.node] != 1 ||
            (shape.nodeUsesActivityTables[layout.node] != 0) != !layout.words.empty()) {
            issues.emplace_back("Incomplete decoder shape for family " + std::to_string(id));
            continue;
        }
        pools[layout.resultPool].emplace_back(layout.resultBase, layout.resultBase + layout.rows.size());
        std::size_t begin = 0;
        for (std::size_t row = 0; row < layout.rows.size(); ++row) {
            const auto& result = layout.rows[row];
            const auto boundary = boundaries.at(family.rows[row].result);
            const auto expected = boundary == partition::noNode ? std::span<const ActivityPlan::WordMask>{} :
                shape.activity.valueMasks(boundary);
            const bool resample = boundary != partition::noNode && shape.activity.values[boundary].eventResample;
            if (result.resultSlot != layout.resultBase + row || result.wordEnd < begin ||
                result.wordEnd > layout.words.size() || result.eventResample != resample ||
                !std::ranges::equal(expected, std::span(layout.words).subspan(begin, result.wordEnd - begin))) {
                issues.emplace_back("Decoder result or activity mismatch in family " + std::to_string(id));
                break;
            }
            begin = result.wordEnd;
        }
        if (begin != layout.words.size())
            issues.emplace_back("Unexpected decoder activity entries in family " + std::to_string(id));
    }
    for (auto& [pool, ranges] : pools) {
        std::ranges::sort(ranges);
        for (std::size_t i = 1; i < ranges.size(); ++i)
            if (ranges[i - 1].second > ranges[i].first)
                issues.emplace_back("Decoder result slots overlap in " + std::string(pool));
    }
}

void checkOutputPorts(const Graph& graph, const partition::Schedule& schedule, const Shape& shape,
                      std::vector<std::string>& issues)
{
    if (!schedule.cones.activityDrivenOutputs) {
        if (!shape.outputPorts.empty() || shape.deferredOutputs)
            issues.emplace_back("Legacy output shape has activity-driven port bindings");
        if (schedule.partitionMode == partition::PartitionMode::EventTwoLayer) {
            if (!shape.outputPorts.empty() || shape.deferredOutputs)
                issues.emplace_back("Event-two-layer requires output publication after convergence");
            std::vector<std::pair<std::string, ValueId>> expected;
            expected.reserve(graph.outputPorts().size() + graph.inoutPorts().size() * 2);
            for (const auto& port : graph.outputPorts())
                expected.emplace_back(port.name, port.value);
            for (const auto& port : graph.inoutPorts()) {
                expected.emplace_back(port.name + "_out", port.out);
                expected.emplace_back(port.name + "_oe", port.oe);
            }
            if (shape.afterOutput.size() != expected.size()) {
                issues.emplace_back("Event-two-layer afterOutput count differs from top-level ports");
                return;
            }
            const auto identifier = [](std::string_view text) {
                std::string name;
                for (const unsigned char ch : text)
                    name += std::isalnum(ch) || ch == '_' ? static_cast<char>(ch) : '_';
                if (name.empty() || std::isdigit(static_cast<unsigned char>(name.front())))
                    name.insert(0, "n_");
                return name;
            };
            for (std::size_t i = 0; i < expected.size(); ++i) {
                const auto& [port, value] = expected[i];
                const auto& statement = shape.afterOutput[i];
                const auto member = "model_." + identifier(port);
                const auto assignment = graph.valueShape(value).empty()
                    ? member + " = " : member + "[";
                if (statement.servedValue != value || statement.code.empty() ||
                    statement.code.find(assignment) == std::string::npos ||
                    (!graph.valueShape(value).empty() && statement.code.find("] = ") == std::string::npos))
                    issues.emplace_back("Event-two-layer afterOutput binding differs for port " + port);
            }
            const auto checkBlocks = [&](std::span<const std::size_t> ends,
                                         std::size_t statements, std::string_view cone) {
                if ((ends.empty() && statements != 0) ||
                    (!ends.empty() && (ends.back() != statements || ends.front() == 0 ||
                     std::ranges::adjacent_find(ends, std::greater_equal{}) != ends.end())))
                    issues.emplace_back("Event-two-layer " + std::string(cone) +
                                        " block boundaries differ from its statements");
            };
            checkBlocks(shape.outputBlockEnds, shape.output.size(), "Output");
            checkBlocks(shape.eventBlockEnds, shape.event.size(), "Event");
        }
        return;
    }
    if (!shape.output.empty() || !shape.outputBlockEnds.empty())
        issues.emplace_back("Activity-driven output shape contains an Output cone");
    const bool expectsDeferredPublication = shape.deferredOutputs && !shape.outputPorts.empty();
    if (expectsDeferredPublication != !shape.afterOutput.empty())
        issues.emplace_back("Activity-driven output shape has inconsistent deferred publication");
    if (shape.outputPorts.size() != graph.outputPorts().size() + 2 * graph.inoutPorts().size()) {
        issues.emplace_back("Activity-driven port binding count differs from the graph");
        return;
    }

    using Source = Shape::OutputPort::Source;
    std::unordered_set<ValueId, ValueIdHash> inputs, published, direct;
    for (const auto& port : graph.inputPorts()) inputs.insert(port.value);
    for (const auto& port : graph.inoutPorts()) inputs.insert(port.in);
    for (const auto& boundary : schedule.boundaries)
        if (boundary.output && boundary.producer != partition::noNode) published.insert(boundary.value);
    std::unordered_set<std::string_view> members;
    std::size_t index = 0;
    const auto checkPort = [&](std::string_view name, ValueId value) {
        const auto& binding = shape.outputPorts[index++];
        const auto def = graph.valueDef(value);
        const auto owner = schedule.cones.operations.find(def);
        const bool compute = owner != schedule.cones.operations.end() && owner->second == partition::Cone::Compute &&
            published.contains(value);
        const bool event = owner != schedule.cones.operations.end() && owner->second == partition::Cone::Event;
        const bool source = binding.source == Source::Compute ? compute
            : binding.source == Source::Event ? event : !def && inputs.contains(value);
        if (binding.value != value || !binding.member.starts_with("model_.") ||
            binding.member.size() == std::string_view("model_.").size() ||
            !members.insert(binding.member).second || !source ||
            (binding.direct && (shape.deferredOutputs || !direct.insert(value).second))) {
            issues.emplace_back("Invalid activity-driven binding for output port " + std::string(name));
        }
    };
    for (const auto& port : graph.outputPorts()) checkPort(port.name, port.value);
    for (const auto& port : graph.inoutPorts()) {
        checkPort(port.name + "_out", port.out);
        checkPort(port.name + "_oe", port.oe);
    }
}

} // namespace

std::vector<std::string> verifyLocalPlan(const Graph& graph, const partition::Schedule& schedule,
                                        const partition::LocalPlan& plan, std::size_t threads)
{
    if (plan.nodes.size() != schedule.nodes.size())
        return {"Stage-three local plan has the wrong node count"};
    std::vector<partition::LocalStats> stats(schedule.nodes.size());
    std::vector<std::uint8_t> changed(schedule.nodes.size());
    // Re-derive each bounded expression, dominating substitute, and cache from
    // the frozen schedule. Comparing one node at a time bounds scratch space.
    partition::replayLocalNodes(graph, schedule, plan.options, threads,
        [&](std::size_t i, const partition::LocalNode& node, const partition::LocalStats& nodeStats) {
            changed[i] = plan.nodes[i] != node;
            stats[i] = nodeStats;
        });
    std::vector<std::string> errors;
    partition::LocalStats total;
    std::array<partition::LocalStats, 3> byKind{};
    const bool legacyProjection = schedule.partitionMode != partition::PartitionMode::EventTwoLayer;
    for (std::size_t i = 0; i < stats.size(); ++i) {
        if (changed[i])
            errors.push_back("Invalid stage-three local rewrite in node " + std::to_string(i));
        total += stats[i];
        if (legacyProjection)
            byKind[static_cast<std::size_t>(schedule.nodes[i].kind)] += stats[i];
    }
    if (total != plan.stats || (legacyProjection && byKind != plan.byKind))
        errors.emplace_back("Stage-three local rewrite count does not match its node plans");
    return errors;
}

std::vector<std::string> verifyShape(const Graph& graph, const partition::Schedule& schedule,
                                    const Shape& shape, std::size_t threads, const partition::LocalPlan* local)
{
    std::vector<std::string> issues;
    if (shape.nodes.size() != schedule.nodes.size() || shape.nodeGates.size() != schedule.nodes.size() ||
        shape.nodeSegments.size() != schedule.nodes.size() ||
        shape.nba.size() != schedule.states.size() || shape.nodeDispatchStatements.size() != schedule.nodes.size() ||
        shape.nodeUsesActivityTables.size() != schedule.nodes.size() ||
        (local && local->nodes.size() != schedule.nodes.size())) {
        issues.emplace_back("Shape partition, gates or NBA table differ from the stage-two checkpoint");
        return issues;
    }
    if (shape.className.empty() || shape.fileStem.empty())
        issues.emplace_back("Shape lacks model class or file name");
    if (shape.boundaryValues.size() != schedule.boundaries.size())
        issues.emplace_back("Shape boundary count differs from the stage-two checkpoint");
    checkBoundaryStorage(shape, schedule, issues);
    if (shape.activity.preciseRoundContinuation &&
        schedule.partitionMode != partition::PartitionMode::EventTwoLayer)
        checkActivity(graph, schedule, shape.activity, threads, issues);
    checkDecoders(schedule, shape, issues);
    const auto boundaryCount = std::min(shape.boundaryValues.size(), schedule.boundaries.size());
    const auto nodeCount = schedule.nodes.size();
    const auto stateEnd = nodeCount + schedule.states.size();
    const auto boundaryEnd = stateEnd + boundaryCount;
    std::vector<std::vector<std::string>> sections(boundaryEnd + shape.fixedPoints.size());
    simplify::parallelFor(sections.size(), threads, [&](std::size_t i) {
        if (i < nodeCount) {
            const auto label = "Compute node " + std::to_string(i);
            const auto& gate = shape.nodeGates[i];
            if (schedule.partitionMode == partition::PartitionMode::EventTwoLayer) {
                const auto& event = schedule.nodes[i].snEvent;
                if (!event || event->kind == partition::EventKind::Empty || gate.empty() ||
                    (event->kind == partition::EventKind::Top && gate != "true") ||
                    (event->kind == partition::EventKind::Gate && gate == "true"))
                    sections[i].emplace_back(label + " has an inconsistent sn_event gate");
            } else if (gate.empty() || (gate == "true") != schedule.nodes[i].gate.empty()) {
                sections[i].emplace_back(label + " has an inconsistent event gate");
            }
            const auto& ends = shape.nodeSegments[i].ends;
            if ((!ends.empty() && (ends.front() == 0 || ends.back() != shape.nodes[i].size() ||
                                   std::ranges::adjacent_find(ends, std::greater_equal{}) != ends.end())) ||
                (ends.empty() && !shape.nodeSegments[i].fields.empty()))
                sections[i].emplace_back(label + " has inconsistent segment boundaries");
            const auto& members = schedule.nodes[i].members;
            if (schedule.nodes[i].decodeFamily || !local ||
                std::ranges::none_of(local->nodes[i].members, &partition::LocalMember::omit)) {
                checkStatements(graph, members, shape.nodes[i], label, sections[i]);
            } else if (local->nodes[i].members.size() != members.size()) {
                sections[i].emplace_back(label + " has an inconsistent local member plan");
            } else {
                std::vector<OperationId> live;
                live.reserve(members.size());
                for (std::size_t member = 0; member < members.size(); ++member)
                    if (!local->nodes[i].members[member].omit)
                        live.push_back(members[member]);
                checkStatements(graph, live, shape.nodes[i], label, sections[i]);
            }
        } else if (i < stateEnd) {
            const auto state = i - nodeCount;
            checkStatements(graph, schedule.states[state].nba, shape.nba[state],
                            "NBA state " + graph.operationDisplayName(schedule.states[state].declaration),
                            sections[i]);
        } else if (i < boundaryEnd) {
            const auto& expected = schedule.boundaries[i - stateEnd];
            const auto actual = shape.boundaryValues[i - stateEnd];
            if (expected.value != actual)
                sections[i].emplace_back("Shape changed boundary for " + graph.valueDisplayName(expected.value));
        } else {
            const auto& unit = shape.fixedPoints[i - boundaryEnd];
            const auto bodyName = readAttribute<std::string>(graph, unit.operation, "bodyGraph");
            const auto* body = bodyName ? graph.owner().findGraph(*bodyName) : nullptr;
            if (unit.name.empty() || unit.diagnostic.empty() || !body)
                sections[i].emplace_back("Incomplete fixed-point shape for " + unit.name);
            else
                checkStatements(*body, body->operations(), unit.body, unit.name, sections[i]);
        }
    });
    for (auto& section : sections)
        issues.insert(issues.end(), std::make_move_iterator(section.begin()), std::make_move_iterator(section.end()));
    checkStatements(graph, schedule.cones.event, shape.event, "Event cone", issues);
    checkStatements(graph, schedule.cones.output, shape.output, "Output cone", issues);
    checkOutputPorts(graph, schedule, shape, issues);
    checkOutputStorage(graph, schedule, shape, issues);
    std::unordered_map<OperationId, std::size_t, OperationIdHash> fixedUses;
    const auto countFixed = [&](std::span<const OperationId> operations) {
        for (const auto op : operations)
            if (graph.opKind(op) == simplify::fixedPoint)
                ++fixedUses[op];
    };
    for (const auto& node : schedule.nodes)
        countFixed(node.members);
    countFixed(schedule.cones.event);
    countFixed(schedule.cones.output);
    std::unordered_set<std::string_view> fixedNames;
    for (const auto& unit : shape.fixedPoints) {
        const auto use = fixedUses.find(unit.operation);
        if (!fixedNames.insert(unit.name).second || use == fixedUses.end() || use->second == 0)
            issues.emplace_back("Unexpected fixed-point instance " + unit.name);
        else
            --use->second;
    }
    for (const auto op : graph.operations())
        if (const auto use = fixedUses.find(op); use != fixedUses.end() && use->second != 0)
            issues.emplace_back("Missing fixed-point shape for " + graph.operationDisplayName(op));
    return issues;
}

} // namespace wolvrix::lib::transform::partition
