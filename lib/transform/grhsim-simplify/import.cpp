#include "transform/grhsim-simplify/simplify.hpp"

#include "../logic_eval.hpp"
#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grh/system_function.hpp"
#include "dialect/grhsim/ops.hpp"

#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::simplify {
namespace {

using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;
using Sources = std::vector<std::string>;

struct Event {
    ValueId signal;
    std::string edge;

    friend bool operator<(const Event& lhs, const Event& rhs)
    {
        return std::tie(lhs.signal.index, lhs.signal.generation, lhs.edge) <
               std::tie(rhs.signal.index, rhs.signal.generation, rhs.edge);
    }
    friend bool operator==(const Event&, const Event&) = default;
};

struct Conversion {
    OperationId operation;
    OperationKind kind{};
    std::size_t eventCount = 0;
    std::vector<Event> events;
    std::vector<std::pair<std::size_t, LogicalType>> views;
    bool reduceCondition = false;
    std::optional<int64_t> writerOrder;
    std::string state;
    std::string functionEffect;
};

struct Declaration {
    OperationId operation;
    LogicalType type;
    grh::InitSpec init;
};

struct Helper {
    OperationId operation;
    ValueId value;
    Sources sources;
    core::detail::FirrtlProvenance provenance;
};

constexpr auto importSourceName = "grhsim-simplify-import";
const LogicalType pulseType{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};

OperationKind translatedKind(OperationKind kind)
{
    switch (kind) {
    case grh::op::registerWritePort: return sim::op::registerWritePort;
    case grh::op::registerWriteMaskPort: return sim::op::registerWriteMaskPort;
    case grh::op::registerWriteArrayPort: return sim::op::registerWriteArrayPort;
    case grh::op::registerWriteArrayMaskPort: return sim::op::registerWriteArrayMaskPort;
    case grh::op::registerFillPort: return sim::op::registerFillPort;
    case grh::op::latchWritePort: return sim::op::latchWritePort;
    case grh::op::systemTask: return sim::op::systemTask;
    case grh::op::systemFunction: return sim::op::systemFunction;
    case grh::op::dpicCall: return sim::op::dpicCall;
    default: return kind;
    }
}

bool scalarLogic(const LogicalType& type)
{
    return type.kind == ValueType::Logic && type.shape.empty();
}

void canonicalize(Sources& sources)
{
    std::ranges::sort(sources);
    sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
}

void append(Sources& into, const Sources& from)
{
    into.insert(into.end(), from.begin(), from.end());
}

Sources sourceNames(std::span<const SemanticId> ids, std::span<const std::string> names)
{
    Sources result;
    result.reserve(ids.size());
    for (const auto id : ids) {
        if (id >= names.size() || names[id].empty())
            throw std::invalid_argument("Invalid SemanticNode source");
        result.push_back(names[id]);
    }
    canonicalize(result);
    return result;
}

slang::SVInt literalBits(std::string_view literal, const LogicalType& type)
{
    if (literal == "x" || literal == "X" || literal == "'x" || literal == "'X")
        return slang::SVInt::createFillX(type.width, type.isSigned);
    if (literal == "z" || literal == "Z" || literal == "?" || literal == "'z" || literal == "'Z")
        return slang::SVInt::createFillZ(type.width, type.isSigned);
    const auto zero = slang::SVInt(type.width, 0, type.isSigned);
    if (literal == "'0") return zero;
    if (literal == "'1") return ~zero;
    auto bits = slang::SVInt::fromString(literal);
    bits.setSigned(type.isSigned);
    return bits.resize(type.width);
}

std::string serializeLiteral(slang::SVInt bits)
{
    return bits.toString(slang::LiteralBase::Hex, true, bits.getBitWidth());
}

class InitialValue {
public:
    InitialValue(const Graph& graph, const std::unordered_set<ValueId, ValueIdHash>& inputValues,
                 const slang::flat_hash_map<OperationId, const Declaration*, OperationIdHash>& declarations)
        : graph_(graph), inputValues_(inputValues), declarations_(declarations) {}

    std::optional<slang::SVInt> get(ValueId value)
    {
        if (const auto it = cached_.find(value); it != cached_.end())
            return it->second;
        const LogicalType type = graph_.valueLogicalType(value);
        if (type.kind != ValueType::Logic || !active_.insert(value).second) return {};
        auto result = evaluate(value, type);
        active_.erase(value);
        if (result) {
            result->setSigned(type.isSigned);
            *result = result->resize(type.width);
            if (type.domain == LogicDomain::TwoState) result->flattenUnknowns();
        }
        cached_.emplace(value, result);
        return result;
    }

private:
    std::optional<slang::SVInt> evaluate(ValueId value, const LogicalType& type)
    {
        if (inputValues_.contains(value)) return slang::SVInt(type.width, 0, type.isSigned);
        const auto producer = graph_.valueDef(value);
        if (!producer)
            return type.domain == LogicDomain::TwoState ? slang::SVInt(type.width, 0, type.isSigned)
                                                        : slang::SVInt::createFillX(type.width, type.isSigned);
        const auto kind = graph_.opKind(producer);
        if (kind == grh::op::constant)
            return literalBits(readAttribute<std::string>(graph_, producer, "constValue").value(), type);
        if (kind == grh::op::registerReadPort || kind == grh::op::latchReadPort) {
            const auto key = kind == grh::op::latchReadPort ? "latchSymbol" : "regSymbol";
            const auto target = graph_.findOperation(readAttribute<std::string>(graph_, producer, key).value());
            const auto& declaration = *declarations_.at(target);
            if (declaration.init.size() == 1 && declaration.init.front().kind == grh::InitKind::Constant)
                return literalBits(declaration.init.front().value, declaration.type);
            return {};
        }
        if (operationEffect(graph_, producer) != OpEffect::Pure) return {};
        const auto operands = graph_.opOperands(producer);
        std::vector<slang::SVInt> arguments;
        arguments.reserve(operands.size());
        for (const auto operand : operands) {
            auto input = get(operand);
            if (!input) return {};
            arguments.push_back(std::move(*input));
        }
        if (kind == grh::op::assign && arguments.size() == 1) return arguments.front();
        return detail::evaluateLogicOperation(graph_, producer, arguments, kind);
    }

    const Graph& graph_;
    const std::unordered_set<ValueId, ValueIdHash>& inputValues_;
    const slang::flat_hash_map<OperationId, const Declaration*, OperationIdHash>& declarations_;
    std::unordered_map<ValueId, std::optional<slang::SVInt>, ValueIdHash> cached_;
    std::unordered_set<ValueId, ValueIdHash> active_;
};

void planDpi(const Graph& graph, OperationId operation, Conversion& conversion)
{
    const auto targetName = readAttribute<std::string>(graph, operation, "targetImportSymbol");
    if (!targetName || targetName->empty()) throw std::invalid_argument("DPI target import is missing");
    if (const auto problem = sim::verifyDpiSignature(graph, operation, 1, conversion.eventCount, true);
        !problem.empty())
        throw std::invalid_argument(problem);
    const auto target = graph.findOperation(*targetName);
    const auto directions = readAttribute<std::vector<std::string>>(graph, target, "argsDirection").value_or(Sources{});
    const auto signs = readAttribute<std::vector<bool>>(graph, target, "argsSigned").value_or(std::vector<bool>{});
    const auto operands = graph.opOperands(operation);
    std::size_t argument = 1;
    for (const std::string_view direction : {"input", "inout"}) {
        for (std::size_t i = 0; i < directions.size(); ++i) {
            if (directions[i] != direction) continue;
            auto type = graph.valueLogicalType(operands[argument]);
            if (type.kind == ValueType::Logic && type.isSigned != signs[i]) {
                type.isSigned = signs[i];
                conversion.views.emplace_back(argument, std::move(type));
            }
            ++argument;
        }
    }
}

Conversion planConversion(const Graph& graph, OperationId operation)
{
    const auto kind = graph.opKind(operation);
    const auto* definition = findOpDefinition(kind);
    if (!definition || (definition->dialect != "grh" && !sim::isWordOperation(kind) && kind != sim::op::packedLogic) ||
        graph.opAttrRange(operation).find("grhsim.partition"))
        throw std::invalid_argument("Import requires an unpartitioned GRH operation");
    if (kind == grh::op::blackbox) {
        const auto module = readAttribute<std::string>(graph, operation, "moduleName").value_or("<unnamed>");
        const auto instance = readAttribute<std::string>(graph, operation, "instanceName").value_or("<unnamed>");
        throw std::invalid_argument("Unsupported blackbox module '" + module + "' at instance '" + instance +
                                    "' requires a linked implementation");
    }
    if (kind == grh::op::instance || kind == grh::op::xmrRead || kind == grh::op::xmrWrite)
        throw std::invalid_argument("Import requires a fully flattened and resolved graph");
    for (const auto value : graph.opResults(operation)) {
        if (graph.valueDef(value) != operation)
            throw std::invalid_argument("Result " + graph.valueDisplayName(value) +
                                        " has a conflicting defining operation");
    }
    if (const auto problem = verifyOpDefinition(graph, operation); !problem.empty())
        throw std::invalid_argument(problem);
    if (const auto problem = definition->verifyInGraph(graph.owner(), graph, operation); !problem.empty())
        throw std::invalid_argument(problem);

    const auto target = translatedKind(kind);
    Conversion conversion;
    conversion.operation = operation;
    conversion.kind = target;
    if (target == kind) return conversion;

    const auto operands = graph.opOperands(operation);
    const auto edges = readAttribute<Sources>(graph, operation, "eventEdge").value_or(Sources{});
    const bool call = target == sim::op::systemTask || target == sim::op::dpicCall;
    const bool writer = sim::isWriter(target);
    for (const auto key : {"event_edges", "TriggerSpec", "triggerMode"})
        if (graph.opAttrRange(operation).find(key))
            throw std::invalid_argument("Unsupported trigger annotation " + std::string(key));
    if (const auto polarity = readAttribute<std::string>(graph, operation, "clkPolarity");
        polarity && (!call || edges.size() != 1 || edges.front() != *polarity))
        throw std::invalid_argument("clkPolarity must agree with the call event edge");

    if (writer) {
        const auto key = target == sim::op::latchWritePort ? "latchSymbol" : "regSymbol";
        conversion.state = readAttribute<std::string>(graph, operation, key).value();
        conversion.writerOrder = readAttribute<int64_t>(graph, operation, "writerOrder").value();
        if (*conversion.writerOrder < 0) throw std::invalid_argument("writerOrder must be nonnegative");
    }
    if (target == sim::op::systemFunction) {
        if (!edges.empty() || graph.opResults(operation).size() != 1 ||
            readAttribute<std::string>(graph, operation, "name").value_or("").empty())
            throw std::invalid_argument("System function needs a name, one result and no events");
        conversion.functionEffect = grh::systemFunctionEffect(graph, operation);
        if (conversion.functionEffect != "pure") {
            for (const auto key : {"sampleId", "sampleScope"})
                if (const auto text = readAttribute<std::string>(graph, operation, key); text && text->empty())
                    throw std::invalid_argument("Non-pure function requires sample identity and scope");
        }
        if (const auto scope = readAttribute<std::string>(graph, operation, sim::kHierScope); scope && scope->empty())
            throw std::invalid_argument("System function hierScope is empty");
        return conversion;
    }
    if (target == sim::op::latchWritePort && !edges.empty())
        throw std::invalid_argument("Latch write uses its enable as a level condition");
    if (edges.size() >= operands.size())
        throw std::invalid_argument("Missing enable or call condition");
    const auto condition = graph.valueLogicalType(operands.front());
    if (!scalarLogic(condition) || (writer && condition.width != 1))
        throw std::invalid_argument("Expected a scalar Logic condition");
    conversion.reduceCondition = condition.width != 1;
    conversion.eventCount = edges.size();
    const std::size_t firstEvent = operands.size() - edges.size();
    for (std::size_t index = 0; index < edges.size(); ++index) {
        const auto value = operands[firstEvent + index];
        const auto type = graph.valueLogicalType(value);
        if (!scalarLogic(type) || type.width != 1 ||
            (edges[index] != "posedge" && edges[index] != "negedge" && edges[index] != "both"))
            throw std::invalid_argument("Event requires one scalar Logic bit and posedge, negedge or both");
        conversion.events.push_back({value, edges[index]});
    }
    std::ranges::sort(conversion.events, std::less<>{});
    conversion.events.erase(std::unique(conversion.events.begin(), conversion.events.end()), conversion.events.end());
    if (call) {
        if (const auto process = readAttribute<std::string>(graph, operation, "procKind"); process && process->empty())
            throw std::invalid_argument("Call process kind is empty");
        readAttribute<bool>(graph, operation, "hasTiming");
    }
    if (target == sim::op::systemTask &&
        (readAttribute<std::string>(graph, operation, "name").value_or("").empty() ||
         !graph.opResults(operation).empty()))
        throw std::invalid_argument("System task needs a name and no results");
    if (target == sim::op::systemTask &&
        readAttribute<std::string>(graph, operation, sim::kLiteralFormat) &&
        (readAttribute<std::string>(graph, operation, "name") != "write" ||
         readAttribute<std::string>(graph, operation, "firrtl.effectKind") != "printf"))
        throw std::invalid_argument("Literal task format requires a FIRRTL printf write");
    if (target == sim::op::systemTask) {
        if (const auto scope = readAttribute<std::string>(graph, operation, sim::kHierScope); scope && scope->empty())
            throw std::invalid_argument("System task hierScope is empty");
    }
    if (target == sim::op::dpicCall) planDpi(graph, operation, conversion);
    if (target == sim::op::registerWriteArrayPort || target == sim::op::registerWriteArrayMaskPort) {
        const std::size_t tail = target == sim::op::registerWriteArrayMaskPort ? 2 : 1;
        for (std::size_t i = 1; i < firstEvent - tail; ++i) {
            auto type = graph.valueLogicalType(operands[i]);
            if (type.kind != ValueType::Logic) throw std::invalid_argument("Array index is not Logic");
            if (!type.shape.empty()) {
                type.shape.clear();
                conversion.views.emplace_back(i, std::move(type));
            }
        }
    }
    return conversion;
}

Helper makeHelper(Graph& graph, OperationKind kind, const LogicalType& type,
                  std::span<const ValueId> operands, std::string_view purpose)
{
    const auto operation = graph.createTemporaryOperation(kind);
    const auto value = graph.createTemporaryValue(type);
    for (const auto operand : operands) graph.addOperand(operation, operand);
    graph.addResult(operation, value);
    graph.setOpSrcLoc(operation, core::detail::makeTransformSrcLoc(importSourceName, purpose));
    return {operation, value, {}};
}

void storeSources(Graph& graph, OperationId operation, const Sources& sources)
{
    if (!sources.empty()) graph.setAttr(operation, sourceAttr, sources);
}

void storeValueSources(Graph& graph, ValueId value, const Sources& sources, Sources& valueSources)
{
    if (sources.empty()) return;
    const auto name = graph.valueDisplayName(value);
    // A temporary display name depends on a local ValueId, which JSON reload
    // may renumber. Intern names for annotated values only.
    if (!graph.valueSymbol(value).valid()) graph.setValueSymbol(value, graph.internSymbol(name));
    for (const auto& source : sources) {
        valueSources.push_back(name);
        valueSources.push_back(source);
    }
}

void publishHelper(Graph& graph, Helper& helper, Sources& valueSources)
{
    core::detail::addFirrtlProvenance(graph, helper.operation, helper.provenance, true);
    if (helper.sources.empty()) return;
    canonicalize(helper.sources);
    storeSources(graph, helper.operation, helper.sources);
    storeValueSources(graph, helper.value, helper.sources, valueSources);
}

} // namespace

bool importGraph(core::Graph& graph, std::size_t threads)
{
    if (graph.metadata(importMetadata) == std::optional<AttributeValue>(true)) return false;
    if (graph.metadata("grhsim.model"))
        throw std::invalid_argument("Stage one requires an ordinary flattened GRH graph");
    if (const auto problem = graph.validateUseLists(threads); !problem.empty()) throw std::invalid_argument(problem);

    const std::vector<OperationId> operations(graph.operations().begin(), graph.operations().end());
    // The undriven-value loop adds only operations. New helper values follow it.
    const auto values = graph.values();
    const auto* tree = graph.semanticTree();
    const auto members = tree ? tree->nodeIds() : std::vector<SemanticId>{};
    std::vector<std::string> names(tree ? tree->nodeCapacity() : 0);
    parallelFor(members.size(), threads, [&](std::size_t index) {
        const auto member = members[index];
        names[member] = tree->qualifiedName(member);
    });
    std::unordered_set<ValueId, ValueIdHash> inputs;
    for (const auto& port : graph.inputPorts()) inputs.insert(port.value);
    for (const auto& port : graph.inoutPorts()) {
        if (const auto driver = graph.valueDef(port.in))
            throw std::invalid_argument("Inout port '" + port.name + "' input is already driven by " +
                                        graph.operationDisplayName(driver));
        inputs.insert(port.in);
    }
    if (const auto external = graph.metadata("firrtl.externalInstanceOutputPorts"))
        for (const auto& name : std::get<Sources>(*external))
            if (const auto value = graph.findValue(name)) inputs.insert(value);

    std::vector<std::unique_ptr<Conversion>> conversions(operations.size());
    std::vector<uint8_t> undriven(values.size());
    std::vector<uint8_t> portMetadata(operations.size());
    parallelFor(operations.size(), threads, [&](std::size_t index) {
        const auto operation = operations[index];
        try {
            auto plan = planConversion(graph, operation);
            const auto attrs = graph.opAttrRange(operation);
            portMetadata[index] = attrs.find("semanticPortNames").has_value() ||
                                  attrs.find("semanticPortNodes").has_value();
            if (plan.kind != graph.opKind(operation))
                conversions[index] = std::make_unique<Conversion>(std::move(plan));
            for (const auto owner : graph.opSemanticIds(operation))
                if (owner >= names.size() || names[owner].empty())
                    throw std::invalid_argument("Invalid SemanticNode source");
        } catch (const std::exception& error) {
            throw std::invalid_argument(graph.operationDisplayName(operation) + ": " + error.what());
        }
    });
    parallelFor(values.size(), threads, [&](std::size_t index) {
        const auto value = values[index];
        const auto type = graph.valueLogicalType(value);
        type.validate();
        for (const auto owner : graph.valueSemanticIds(value))
            if (owner >= names.size() || names[owner].empty())
                throw std::invalid_argument("Invalid SemanticNode source");
        undriven[index] = !graph.valueDef(value) && !inputs.contains(value) &&
            (!graph.valueUsers(value).empty() || graph.valueIsOutput(value) || graph.valueIsInout(value));
        if (undriven[index] && type.kind != ValueType::Logic)
            throw std::invalid_argument(graph.valueDisplayName(value) + ": undriven non-Logic value");
    });

    slang::flat_hash_map<OperationId, ValueType, OperationIdHash> inferredStateKinds;
    std::map<std::string, std::set<int64_t>, std::less<>> orders;
    std::vector<Declaration> declarations;
    for (std::size_t i = 0; i < operations.size(); ++i) {
        const auto operation = operations[i];
        const auto& conversion = conversions[i];
        if (conversion && conversion->writerOrder &&
            !orders[conversion->state].insert(*conversion->writerOrder).second)
            throw std::invalid_argument(graph.operationDisplayName(operation) + ": duplicate writerOrder for " + conversion->state);
        const auto kind = graph.opKind(operation);
        if (grh::isRegisterReadPortKind(kind) || kind == grh::op::latchReadPort) {
            const auto key = kind == grh::op::latchReadPort ? "latchSymbol" : "regSymbol";
            const auto target = graph.referencedOperation(operation, key);
            const auto readKind = graph.valueType(graph.opResults(operation).front());
            const auto [it, inserted] = inferredStateKinds.emplace(target, readKind);
            if (!inserted && it->second != readKind)
                throw std::invalid_argument(graph.operationDisplayName(operation) + ": incompatible state reader types");
        }
    }
    for (const auto operation : operations) {
        const auto kind = graph.opKind(operation);
        if (kind != grh::op::registerDecl && kind != grh::op::latch) continue;
        auto type = grh::stateLogicalType(graph, operation);
        auto init = grh::stateInitSpec(graph, operation);
        if (!graph.opAttrRange(operation).find("valueType"))
            if (const auto found = inferredStateKinds.find(operation); found != inferredStateKinds.end())
                type.kind = found->second;
        type = type.normalized();
        if (type.kind != ValueType::Logic && grh::explicitStateInitSpec(graph, operation).empty())
            init = {{grh::InitKind::Constant, type.kind == ValueType::String ? "" : "0"}};
        grh::validateInitSpec(type, init);
        declarations.push_back({operation, std::move(type), std::move(init)});
    }
    slang::flat_hash_map<OperationId, const Declaration*, OperationIdHash> stateByOperation;
    for (const auto& state : declarations) stateByOperation.emplace(state.operation, &state);
    for (const auto& conversion : conversions) {
        if (!conversion || !conversion->writerOrder) continue;
        const auto operation = conversion->operation;
        const auto& type = stateByOperation.at(graph.findOperation(conversion->state))->type;
        const auto operands = graph.opOperands(operation);
        const auto kind = conversion->kind;
        const bool masked = kind == sim::op::latchWritePort || kind == sim::op::registerWriteMaskPort ||
                            kind == sim::op::registerWriteArrayMaskPort;
        const auto tail = operands.size() - conversion->eventCount;
        const auto data = graph.valueLogicalType(operands[tail - (masked ? 2 : 1)]);
        if (data.kind != type.kind || data.domain != type.domain)
            throw std::invalid_argument(graph.operationDisplayName(operation) + ": write data kind/domain differs from the declaration");
        if (masked) {
            const auto mask = graph.valueLogicalType(operands[tail - 1]);
            if (mask.kind != ValueType::Logic || mask.domain != type.domain)
                throw std::invalid_argument(graph.operationDisplayName(operation) + ": write mask kind/domain differs from the declaration");
        }
    }

    // Every unique detector is planned in signal/edge order before any edits.
    std::map<Event, Helper> detectors;
    std::map<Event, std::optional<slang::SVInt>> initial;
    InitialValue evaluate(graph, inputs, stateByOperation);
    for (const auto& conversion : conversions) {
        if (!conversion) continue;
        for (const auto& event : conversion->events) {
            if (detectors.try_emplace(event).second) initial.emplace(event, evaluate.get(event.signal));
        }
    }

    // Keep SemanticNode memberships until the validated rewrite has used them.
    // This avoids an owned source vector for every operation and value.
    Sources valueSources;
    const bool provenance = core::detail::firrtlProvenanceEnabled();
    for (std::size_t index = 0; index < values.size(); ++index) {
        const auto value = values[index];
        if (names.empty() && !undriven[index]) continue;
        const auto sources = sourceNames(graph.valueSemanticIds(value), names);
        storeValueSources(graph, value, sources, valueSources);
        if (!undriven[index]) continue;
        const auto operation = graph.createTemporaryOperation(grh::op::constant);
        graph.addResult(operation, value);
        const auto type = graph.valueLogicalType(value);
        graph.setAttr(operation, "constValue", std::to_string(type.width) +
                      (type.domain == LogicDomain::TwoState ? "'h0" : "'hx"));
        graph.setOpSrcLoc(operation, core::detail::makeTransformSrcLoc(importSourceName, "undriven"));
        if (provenance)
            core::detail::markFirrtlSynthetic(graph, operation, std::span(&value, 1));
        storeSources(graph, operation, sources);
    }
    for (const auto& state : declarations) {
        grh::setStateLogicalType(graph, state.operation, state.type);
        grh::setStateInitSpec(graph, state.operation, state.init);
    }
    for (auto& [event, detector] : detectors) {
        detector = makeHelper(graph, sim::op::edgeDetect, pulseType, std::span(&event.signal, 1), "edge-detector");
        graph.setAttr(detector.operation, "edge", event.edge);
        graph.setAttr(detector.operation, "sampleScope", std::string("event-round"));
        graph.setAttr(detector.operation, "historyUpdate", std::string("unconditional"));
        const auto& previous = initial.at(event);
        graph.setAttr(detector.operation, "prevInit", previous ? serializeLiteral(*previous) : "1'h0");
        if (!previous) graph.setAttr(detector.operation, "prevInitFallback", true);
    }

    std::map<std::pair<uint32_t, uint32_t>, Helper> joins;
    Helper always;
    for (std::size_t index = 0; index < operations.size(); ++index) {
        const auto operation = operations[index];
        if (names.empty() && !conversions[index]) continue;
        const auto sources = sourceNames(graph.opSemanticIds(operation), names);
        storeSources(graph, operation, sources);
        if (!conversions[index]) continue;
        const auto& conversion = *conversions[index];
        const auto origin = provenance ? core::detail::firrtlProvenance(graph, operation)
                                       : core::detail::FirrtlProvenance{};
        const auto kind = conversion.kind;
        if (kind == sim::op::systemFunction) {
            graph.setAttr(operation, "effect", conversion.functionEffect);
            if (conversion.functionEffect != "pure") {
                if (!graph.opAttrRange(operation).find("sampleId"))
                    graph.setAttr(operation, "sampleId", "grhsim.sample/" + graph.operationDisplayName(operation));
                if (!graph.opAttrRange(operation).find("sampleScope"))
                    graph.setAttr(operation, "sampleScope", std::string("eval"));
            }
        } else if (kind != sim::op::latchWritePort) {
            const auto inputOperands = graph.opOperands(operation);
            std::vector<ValueId> operands(inputOperands.begin(), inputOperands.end() - conversion.eventCount);
            if (conversion.reduceCondition) {
                const auto source = operands.front();
                const LogicalType type{ValueType::Logic, 1, false, graph.valueDomain(source), {}};
                auto helper = makeHelper(graph, grh::op::reduceOr, type, std::span(&source, 1), "call-condition");
                helper.sources = sources;
                helper.provenance = origin;
                publishHelper(graph, helper, valueSources);
                operands.front() = helper.value;
            }
            for (const auto& [slot, type] : conversion.views) {
                const auto source = operands[slot];
                auto helper = makeHelper(graph, grh::op::assign, type, std::span(&source, 1), "operand-view");
                helper.sources = sources;
                helper.provenance = origin;
                publishHelper(graph, helper, valueSources);
                operands[slot] = helper.value;
            }
            ValueId fire;
            const auto async = readAttribute<int64_t>(graph, operation, "firrtl.asyncResetOperand");
            for (const auto& event : conversion.events) {
                auto& detector = detectors.at(event);
                if (async && static_cast<std::size_t>(*async) < inputOperands.size() &&
                    inputOperands[*async] == event.signal)
                    graph.setAttr(detector.operation, "initialAsyncReset", true);
                append(detector.sources, sources);
                if (provenance) core::detail::mergeFirrtlProvenance(detector.provenance, origin);
                if (!fire) {
                    fire = detector.value;
                    continue;
                }
                const auto [entry, inserted] = joins.try_emplace(std::pair{fire.index, detector.value.index});
                if (inserted) {
                    const ValueId args[]{fire, detector.value};
                    entry->second = makeHelper(graph, grh::op::bitOr, pulseType, args, "event-gate");
                }
                append(entry->second.sources, sources);
                if (provenance) core::detail::mergeFirrtlProvenance(entry->second.provenance, origin);
                fire = entry->second.value;
            }
            if (!fire) {
                if (!always.value) {
                    always = makeHelper(graph, grh::op::constant, pulseType, {}, "always-fire");
                    graph.setAttr(always.operation, "constValue", std::string("1'h1"));
                }
                append(always.sources, sources);
                if (provenance) core::detail::mergeFirrtlProvenance(always.provenance, origin);
                fire = always.value;
            }
            operands.insert(operands.begin(), fire);
            graph.replaceOperands(operation, operands);
            if (kind == sim::op::systemTask || kind == sim::op::dpicCall) {
                const bool eventDriven = !conversion.events.empty();
                graph.setAttr(operation, "eventDriven", eventDriven);
                if (!graph.opAttrRange(operation).find("procKind"))
                    graph.setAttr(operation, "procKind", std::string(eventDriven ? "always" : "always_comb"));
                if (!graph.opAttrRange(operation).find("hasTiming"))
                    graph.setAttr(operation, "hasTiming", eventDriven);
            }
        }
        graph.setOpKind(operation, kind);
        for (const auto key : {"eventEdge", "clkPolarity", "firrtl.clockOperand", "firrtl.asyncResetOperand"})
            graph.eraseAttr(operation, key);
    }
    for (auto& entry : detectors) publishHelper(graph, entry.second, valueSources);
    for (auto& entry : joins) publishHelper(graph, entry.second, valueSources);
    if (always.value) publishHelper(graph, always, valueSources);
    if (!members.empty()) graph.replaceSemanticNodes(members, {});
    for (std::size_t i = 0; i < operations.size(); ++i) {
        if (!portMetadata[i]) continue;
        const auto operation = operations[i];
        graph.eraseAttr(operation, "semanticPortNames");
        graph.eraseAttr(operation, "semanticPortNodes");
    }
    const auto converted = graph.operations();
    parallelFor(converted.size(), threads, [&](std::size_t index) {
        const auto operation = converted[index];
        if (const auto problem = verifyOpDefinition(graph, operation); !problem.empty())
            throw std::logic_error("Stage-one import generated an invalid operation " +
                                   graph.operationDisplayName(operation) + ": " + problem);
    });
    if (!valueSources.empty()) graph.setMetadata(valueSourcesMetadata, std::move(valueSources));
    graph.setMetadata(importMetadata, true);
    graph.setMetadata("grhsim.model", std::string("event-staged"));
    return true;
}

} // namespace wolvrix::lib::transform::simplify
