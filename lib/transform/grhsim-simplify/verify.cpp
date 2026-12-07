#include "transform/grhsim-simplify/simplify.hpp"

#include "transform/grhsim-guide/static-activity.hpp"
#include "transform/grhsim-partition/decode.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <charconv>
#include <cmath>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

using ValueSet = std::unordered_set<ValueId, ValueIdHash>;
using OpIndex = std::unordered_map<OperationId, std::size_t, OperationIdHash>;

bool validRate(double rate)
{
    return std::isfinite(rate) && rate >= 0.0 && rate <= 1.0;
}

bool preImportOperation(OperationKind kind)
{
    return grh::isRegisterWritePortKind(kind) || kind == grh::op::latchWritePort ||
           kind == grh::op::systemTask || kind == grh::op::systemFunction || kind == grh::op::dpicCall ||
           kind == grh::op::xmrRead || kind == grh::op::xmrWrite || kind == grh::op::instance ||
           kind == grh::op::blackbox;
}

std::string verifyFire(const Graph& graph, OperationId operation)
{
    const auto kind = graph.opKind(operation);
    const auto operands = graph.opOperands(operation);
    const bool call = kind == sim::op::systemTask || kind == sim::op::dpicCall;
    if (kind == sim::op::latchWritePort || (!sim::isWriter(kind) && !call))
        return {};
    const auto fire = operands.front();
    if (call && !readAttribute<bool>(graph, operation, "eventDriven").value()) {
        const auto definition = graph.valueDef(fire);
        if (!definition || graph.opKind(definition) != grh::op::constant ||
            readAttribute<std::string>(graph, definition, "constValue") != "1'h1")
            return "eventless call requires the constant true gate";
        return {};
    }

    std::vector<ValueId> pending{fire};
    std::unordered_set<ValueId, ValueIdHash> visited;
    uint32_t previous = 0;
    while (!pending.empty()) {
        const auto value = pending.back();
        pending.pop_back();
        const auto producer = graph.valueDef(value);
        if (!producer || !visited.insert(value).second)
            return "event gate has a missing or repeated contributor";
        if (graph.opKind(producer) == sim::op::edgeDetect) {
            if (producer.index <= previous)
                return "event detectors are not in canonical order";
            previous = producer.index;
            continue;
        }
        const auto args = graph.opOperands(producer);
        if (graph.opKind(producer) != grh::op::bitOr || args.size() != 2)
            return "event gate must consist of edge detectors joined by OR";
        pending.push_back(args[1]);
        pending.push_back(args[0]);
    }
    return {};
}

void verifyRows(const Graph& graph, std::string_view key, bool rates,
                const std::unordered_set<std::string>& names, std::vector<std::string>& issues)
{
    const auto metadata = graph.metadata(key);
    if (!metadata)
        return;
    const auto* rows = std::get_if<std::vector<std::string>>(&*metadata);
    if (!rows || rows->size() % 2 != 0) {
        issues.push_back("Invalid annotation rows in " + std::string(key));
        return;
    }
    std::set<std::pair<std::string_view, std::string_view>> seen;
    for (std::size_t i = 0; i < rows->size(); i += 2) {
        const auto& value = (*rows)[i];
        const auto& data = (*rows)[i + 1];
        bool valid = names.contains(value) && !data.empty();
        if (rates) {
            double rate = 0;
            const auto end = data.data() + data.size();
            const auto result = std::from_chars(data.data(), end, rate);
            valid = valid && result.ec == std::errc{} && result.ptr == end && validRate(rate);
        }
        if (!valid || !seen.emplace(value, rates ? std::string_view{} : std::string_view(data)).second)
            issues.push_back(value + ": invalid or repeated annotation in " + std::string(key));
    }
}

} // namespace

std::vector<std::string> verifyGraph(const Graph& graph, std::size_t threads)
{
    std::vector<std::string> issues;
    if (graph.metadata(importMetadata) != AttributeValue(true) ||
        graph.metadata("grhsim.model") != AttributeValue(std::string("event-staged")))
        issues.push_back("Expected an imported event-staged graph");
    if (const auto* tree = graph.semanticTree(); tree && !tree->nodeIds().empty())
        issues.push_back("Stage one retains SemanticNode ownership");
    const auto isLiveBoundary = [](const SemanticBoundaryUse& use) { return use.source || use.target; };
    if (!graph.semanticBindings().empty() || std::ranges::any_of(graph.semanticBoundaryUses(), isLiveBoundary))
        issues.push_back("Stage one retains semantic bindings or boundaries");
    if (const auto problem = graph.validateUseLists(); !problem.empty())
        issues.push_back(problem);
    const auto rate = graph.metadata(guide::activityMetadata);
    if (!rate || !std::holds_alternative<double>(*rate) || !validRate(std::get<double>(*rate)))
        issues.push_back("Invalid or missing default activity rate");
    const auto declarationProblems = graph.validateDeclaredSymbols();
    issues.insert(issues.end(), declarationProblems.begin(), declarationProblems.end());
    try {
        partition::readDecodeFamilies(graph);
    } catch (const std::exception& error) {
        issues.push_back(error.what());
    }

    const auto operations = graph.operations();
    const auto values = graph.values();
    const ValueSet valueSet(values.begin(), values.end());
    ValueSet inputs;
    for (const auto& port : graph.inputPorts()) {
        inputs.insert(port.value);
        if (!valueSet.contains(port.value) || !graph.valueIsInput(port.value) || graph.valueDef(port.value))
            issues.push_back("Invalid input port " + port.name);
    }
    for (const auto& port : graph.outputPorts()) {
        if (!valueSet.contains(port.value) || !graph.valueIsOutput(port.value))
            issues.push_back("Invalid output port " + port.name);
    }
    for (const auto& port : graph.inoutPorts()) {
        inputs.insert(port.in);
        for (const auto value : {port.in, port.out, port.oe})
            if (!valueSet.contains(value) || !graph.valueIsInout(value))
                issues.push_back("Invalid inout port " + port.name);
        if (valueSet.contains(port.in)) {
            if (const auto driver = graph.valueDef(port.in))
                issues.push_back("Inout port '" + port.name + "' input is already driven by " +
                                 graph.operationDisplayName(driver));
        }
    }
    if (const auto rows = graph.metadata("firrtl.externalInstanceOutputPorts")) {
        if (const auto* names = std::get_if<std::vector<std::string>>(&*rows))
            for (const auto& name : *names)
                if (const auto value = graph.findValue(name))
                    inputs.insert(value);
    }
    OpIndex index;
    for (std::size_t i = 0; i < operations.size(); ++i)
        index.emplace(operations[i], i);

    std::vector<std::string> valueIssues(values.size());
    std::vector<std::string> valueNames(values.size());
    parallelFor(values.size(), threads, [&](std::size_t i) {
        const auto value = values[i];
        valueNames[i] = graph.valueDisplayName(value);
        try {
            graph.valueLogicalType(value).validate();
            if (!graph.valueSemanticIds(value).empty())
                throw std::runtime_error("retains SemanticNode ownership");
            const auto producer = graph.valueDef(value);
            if (producer && !index.contains(producer))
                throw std::runtime_error("references an absent producer");
            if (!producer && !inputs.contains(value) &&
                (!graph.valueUsers(value).empty() || graph.valueIsOutput(value)))
                throw std::runtime_error("has no producer or external source");
        } catch (const std::exception& error) {
            valueIssues[i] = valueNames[i] + ": " + error.what();
        }
    });
    const std::unordered_set<std::string> names(valueNames.begin(), valueNames.end());
    verifyRows(graph, valueSourcesMetadata, false, names, issues);
    verifyRows(graph, guide::valueActivitiesMetadata, true, names, issues);

    std::vector<std::string> operationIssues(operations.size());
    std::vector<std::vector<std::size_t>> predecessors(operations.size());
    parallelFor(operations.size(), threads, [&](std::size_t i) {
        const auto operation = operations[i];
        try {
            const auto kind = graph.opKind(operation);
            if (preImportOperation(kind))
                throw std::runtime_error("unconverted operation in stage-one graph");
            if (!graph.opSemanticIds(operation).empty())
                throw std::runtime_error("retains SemanticNode ownership");
            for (const auto operand : graph.opOperands(operation)) {
                if (!valueSet.contains(operand))
                    throw std::runtime_error("operand is absent from the graph");
                if (const auto producer = graph.valueDef(operand))
                    predecessors[i].push_back(std::as_const(index).at(producer));
            }
            for (const auto result : graph.opResults(operation)) {
                if (!valueSet.contains(result) || graph.valueDef(result) != operation)
                    throw std::runtime_error("result does not reference this operation");
            }
            if (const auto problem = verifyOpDefinition(graph, operation); !problem.empty())
                throw std::runtime_error(problem);
            const auto* definition = findOpDefinition(graph.opKind(operation));
            if (const auto problem = definition->verifyInGraph(graph.owner(), graph, operation); !problem.empty())
                throw std::runtime_error(problem);
            if (const auto problem = verifyReadAccess(graph, operation); !problem.empty())
                throw std::runtime_error(problem);
            if (kind == grh::op::registerDecl || kind == grh::op::latch) {
                if (!graph.operationSymbol(operation).valid())
                    throw std::runtime_error("state declaration has no stable symbol");
                auto type = grh::stateLogicalType(graph, operation);
                grh::validateInitSpec(type, grh::explicitStateInitSpec(graph, operation));
            }
            const auto activityRate = readAttribute<double>(graph, operation, guide::activityAttr);
            if (!activityRate || !validRate(*activityRate))
                throw std::runtime_error("invalid or missing operation activity rate");
            if (const auto attribute = graph.opAttrRange(operation).find(sourceAttr)) {
                const auto owned = attribute->value().toOwned();
                const auto* source = std::get_if<std::vector<std::string>>(&owned);
                if (!source || !std::ranges::is_sorted(*source) ||
                    std::ranges::adjacent_find(*source) != source->end() ||
                    std::ranges::find(*source, "") != source->end())
                    throw std::runtime_error("invalid operation source annotation");
            }
            if (const auto problem = verifyFire(graph, operation); !problem.empty())
                throw std::runtime_error(problem);
        } catch (const std::exception& error) {
            operationIssues[i] = graph.operationDisplayName(operation) + ": " + error.what();
        }
    });
    for (const auto& error : valueIssues)
        if (!error.empty())
            issues.push_back(error);
    for (const auto& error : operationIssues)
        if (!error.empty())
            issues.push_back(error);

    std::map<std::pair<std::string, int64_t>, OperationId> writers;
    std::set<std::pair<uint32_t, std::string>> detectors;
    std::unordered_set<std::string> bodies;
    for (std::size_t i = 0; i < operations.size(); ++i) {
        if (!operationIssues[i].empty())
            continue;
        const auto operation = operations[i];
        const auto kind = graph.opKind(operation);
        const auto describe = [&] { return graph.operationDisplayName(operation); };
        if (sim::isWriter(kind)) {
            const auto key = kind == sim::op::latchWritePort ? "latchSymbol" : "regSymbol";
            const auto target = readAttribute<std::string>(graph, operation, key).value();
            const auto order = readAttribute<int64_t>(graph, operation, "writerOrder").value();
            const auto [existing, inserted] = writers.try_emplace(std::pair{target, order}, operation);
            if (!inserted)
                issues.push_back(describe() + ": duplicate writerOrder with " + graph.operationDisplayName(existing->second));
        } else if (kind == fixedPoint) {
            const auto name = readAttribute<std::string>(graph, operation, "bodyGraph").value();
            if (!bodies.insert(name).second)
                issues.push_back(describe() + ": fixed-point body has multiple owning operations");
        } else if (kind == sim::op::edgeDetect) {
            const auto signal = graph.opOperands(operation).front();
            const auto edge = readAttribute<std::string>(graph, operation, "edge").value();
            if (!detectors.emplace(signal.index, edge).second)
                issues.push_back(describe() + ": duplicate edge detector identity");
        }
    }

    std::vector<std::vector<std::size_t>> successors(operations.size());
    std::vector<std::size_t> ready;
    std::vector<std::size_t> indegree(operations.size());
    for (std::size_t i = 0; i < predecessors.size(); ++i) {
        indegree[i] = predecessors[i].size();
        if (indegree[i] == 0)
            ready.push_back(i);
        for (const auto dependency : predecessors[i])
            successors[dependency].push_back(i);
    }
    for (std::size_t cursor = 0; cursor < ready.size(); ++cursor)
        for (const auto successor : successors[ready[cursor]])
            if (--indegree[successor] == 0)
                ready.push_back(successor);
    if (const auto cycle = std::ranges::find_if(indegree, [](auto degree) { return degree != 0; }); cycle != indegree.end()) {
        const auto operation = operations[static_cast<std::size_t>(cycle - indegree.begin())];
        issues.push_back(graph.operationDisplayName(operation) + ": outer graph contains a data dependency cycle");
    }
    return issues;
}
} // namespace wolvrix::lib::transform::simplify
