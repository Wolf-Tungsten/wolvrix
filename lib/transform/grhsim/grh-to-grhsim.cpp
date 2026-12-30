#include "transform/grhsim/grh-to-grhsim.hpp"
#include "partition-internal.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim/validation.hpp"
#include "transform/verify.hpp"
#include "ingest/node_attributes.hpp"

#include "slang/numeric/SVInt.h"

#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::grhsim {
namespace {
using namespace core;

struct StateConversion {
    OperationId declaration;
    LogicalType type;
    ::wolvrix::lib::dialect::grh::InitSpec init;
};

struct EventInput {
    ValueId value;
    std::string edge;
    std::string previous;
    bool fallback = false;
};

struct OpConversion {
    OperationId operation;
    OperationKind kind;
    std::vector<EventInput> events;
    int64_t writerOrder = -1;
    std::vector<std::pair<std::size_t, LogicalType>> inputViews;
    std::optional<std::string> literalFormat;
    ValueId literalFormatValue;
    bool exempt = false;
};

struct EventKey {
    ValueId value;
    std::string_view edge;
    std::string_view previous;
    bool fallback;
    std::string_view sampleScope;
    std::string_view historyUpdate;

    bool operator==(const EventKey&) const = default;
};

struct EventKeyHash {
    std::size_t operator()(const EventKey& key) const noexcept {
        std::size_t hash = ValueIdHash{}(key.value);
        const auto mix = [&](std::size_t value) {
            hash ^= value + 0x9e3779b9u + (hash << 6) + (hash >> 2);
        };
        mix(std::hash<std::string_view>{}(key.edge));
        mix(std::hash<std::string_view>{}(key.previous));
        mix(std::hash<bool>{}(key.fallback));
        mix(std::hash<std::string_view>{}(key.sampleScope));
        mix(std::hash<std::string_view>{}(key.historyUpdate));
        return hash;
    }
};

struct JoinKey {
    ValueId left;
    ValueId right;
    bool operator==(const JoinKey&) const = default;
};

struct JoinKeyHash {
    std::size_t operator()(const JoinKey& key) const noexcept {
        const auto left = ValueIdHash{}(key.left);
        const auto right = ValueIdHash{}(key.right);
        return left ^ (right + 0x9e3779b9u + (left << 6) + (left >> 2));
    }
};

// Keep source references outside the append-only graph pools until each shared
// helper's complete provenance is known. Repeated consumers of a large clock
// neither rescan its identities nor leave every intermediate union in the pool.
class HelperMetadata {
public:
    std::size_t add(OperationId operation, ValueId value) {
        records_.push_back({operation, value});
        return records_.size() - 1;
    }

    void addOperation(std::size_t index, OperationId source, bool origin) {
        if (!source) return;
        auto& record = records_[index];
        const auto [it, inserted] = record.operationIndices.emplace(source, record.operations.size());
        if (inserted) record.operations.push_back({source, origin});
        else record.operations[it->second].origin |= origin;
    }

    void addValue(std::size_t index, ValueId source) {
        if (!source) return;
        auto& record = records_[index];
        if (record.valueSet.insert(source).second) record.values.push_back(source);
    }

    void publish(Graph& graph) const {
        std::vector<SemanticId> ids;
        std::unordered_set<SemanticId> seen;
        std::vector<std::string> origins;
        for (const auto& record : records_) {
            ids.clear(); seen.clear(); origins.clear();
            // Each source role retains first-use order; operation identities
            // precede value identities on the shared operation and its result.
            const auto append = [&](std::span<const SemanticId> source) {
                for (const auto id : source)
                    if (seen.insert(id).second) ids.push_back(id);
            };
            for (const auto& source : record.operations) {
                append(graph.opSemanticIds(source.operation));
                if (source.origin)
                    if (const auto paths = core::detail::getOriginModules(graph, source.operation))
                        core::detail::appendOriginModules(origins, *paths);
            }
            for (const auto source : record.values) append(graph.valueSemanticIds(source));
            graph.setOpSemanticIds(record.operation, ids);
            graph.setValueSemanticIds(record.value, ids);
            if (!origins.empty()) graph.setAttr(record.operation, core::detail::kOriginModulesKey, origins);
        }
    }

private:
    struct OperationSource {
        OperationId operation;
        bool origin;
    };
    struct Record {
        OperationId operation;
        ValueId value;
        std::vector<OperationSource> operations;
        std::unordered_map<OperationId, std::size_t, OperationIdHash> operationIndices;
        std::vector<ValueId> values;
        std::unordered_set<ValueId, ValueIdHash> valueSet;
    };
    std::vector<Record> records_;
};

struct EventHelper {
    ValueId pulse;
    std::size_t metadata;
};

slang::SVInt parseBits(std::string_view literal, int32_t width, std::optional<bool> sign = std::nullopt)
{
    if (literal == "x" || literal == "X" || literal == "'x" || literal == "'X")
        return slang::SVInt::createFillX(width, sign.value_or(false));
    if (literal == "z" || literal == "Z" || literal == "?" || literal == "'z" || literal == "'Z")
        return slang::SVInt::createFillZ(width, sign.value_or(false));
    if (literal == "'1") return ~slang::SVInt(width, 0, sign.value_or(false));
    if (literal == "'0") return slang::SVInt(width, 0, sign.value_or(false));
    auto bits = slang::SVInt::fromString(literal);
    if (sign) bits.setSigned(*sign);
    return bits.resize(width);
}

std::string projectLiteral(std::string_view literal, int32_t width, bool sign, LogicDomain domain)
{
    auto bits = parseBits(literal, width, sign);
    if (domain == LogicDomain::TwoState) bits.flattenUnknowns();
    return bits.toString(slang::LiteralBase::Hex, true, bits.getBitWidth());
}

uint64_t mask(int32_t width)
{
    return width >= 64 ? ~uint64_t{0} : (uint64_t{1} << width) - 1;
}

// Keep the legacy edge-history initialization policy, including its fallback
// for unsupported cones, wide/shaped values and mismatched init literal widths.
class EventInitialValue {
public:
    EventInitialValue(const Graph& graph, const std::vector<StateConversion>& states,
                      LogicDomain domain) : graph_(graph), domain_(domain)
    {
        for (const auto& state : states) states_.emplace(state.declaration, &state);
        for (const auto& port : graph.inoutPorts()) inputs_.insert(port.in);
    }

    std::optional<uint64_t> eval(ValueId value, uint32_t depth = 0)
    {
        if (depth > 64) return std::nullopt;
        const auto type = graph_.valueLogicalType(value);
        if (type.kind != ValueType::Logic || !type.shape.empty() || type.width > 64)
            return std::nullopt;
        if (const auto it = memo_.find(value); it != memo_.end()) return it->second;
        const auto result = compute(value, depth);
        if (result) memo_.emplace(value, result);
        return result;
    }

private:
    std::optional<uint64_t> compute(ValueId value, uint32_t depth)
    {
        const auto width = graph_.valueWidth(value);
        if (graph_.valueIsInput(value) || inputs_.contains(value)) return 0;
        const auto producer = graph_.valueDef(value);
        if (!producer) return domain_ == LogicDomain::TwoState ? std::optional<uint64_t>{0} : std::nullopt;
        const auto kind = graph_.opKind(producer);
        const auto operands = graph_.opOperands(producer);
        if (kind == ::wolvrix::lib::dialect::grh::op::constant)
        {
            auto bits = parseBits(core::readAttribute<std::string>(graph_, producer, "constValue").value(), width);
            bits.flattenUnknowns();
            return bits.getRawPtr()[0] & mask(width);
        }
        if (kind == ::wolvrix::lib::dialect::grh::op::registerReadPort || kind == ::wolvrix::lib::dialect::grh::op::latchReadPort)
        {
            const auto symbol = core::readAttribute<std::string>(graph_, producer,
                kind == ::wolvrix::lib::dialect::grh::op::latchReadPort ? "latchSymbol" : "regSymbol");
            if (!symbol) return std::nullopt;
            const auto it = states_.find(graph_.findOperation(*symbol));
            if (it == states_.end() || !it->second->type.shape.empty()) return std::nullopt;
            for (const auto& init : it->second->init)
            {
                if (init.kind != ::wolvrix::lib::dialect::grh::InitKind::Constant) continue;
                const auto quote = init.value.find('\'');
                if (quote != std::string::npos && quote != 0)
                {
                    int32_t declared = 0;
                    const auto parsed = std::from_chars(init.value.data(), init.value.data() + quote, declared);
                    if (parsed.ec != std::errc{} || declared != width) return std::nullopt;
                }
                auto bits = parseBits(init.value, width);
                bits.flattenUnknowns();
                return bits.getRawPtr()[0] & mask(width);
            }
            return std::nullopt;
        }
        if (kind == ::wolvrix::lib::dialect::grh::op::concat)
        {
            uint64_t result = 0;
            int32_t offset = 0;
            for (std::size_t i = operands.size(); i-- > 0;)
            {
                const auto part = eval(operands[i], depth + 1);
                const auto partWidth = graph_.valueWidth(operands[i]);
                if (!part || partWidth > 64 - offset) return std::nullopt;
                result |= (*part & mask(partWidth)) << offset;
                offset += partWidth;
            }
            return result & mask(width);
        }
        if (operands.empty() || operands.size() > 3) return std::nullopt;
        std::array<uint64_t, 3> args{};
        for (std::size_t i = 0; i < operands.size(); ++i)
        {
            const auto arg = eval(operands[i], depth + 1);
            if (!arg) return std::nullopt;
            args[i] = *arg;
        }
        if (kind == ::wolvrix::lib::dialect::grh::op::bitNot && operands.size() == 1) return ~args[0] & mask(width);
        if (kind == ::wolvrix::lib::dialect::grh::op::logicNot && operands.size() == 1) return args[0] == 0;
        if (operands.size() == 2)
        {
            if (kind == ::wolvrix::lib::dialect::grh::op::bitAnd) return (args[0] & args[1]) & mask(width);
            if (kind == ::wolvrix::lib::dialect::grh::op::bitOr) return (args[0] | args[1]) & mask(width);
            if (kind == ::wolvrix::lib::dialect::grh::op::bitXor) return (args[0] ^ args[1]) & mask(width);
            if (kind == ::wolvrix::lib::dialect::grh::op::bitXnor) return ~(args[0] ^ args[1]) & mask(width);
            if (kind == ::wolvrix::lib::dialect::grh::op::logicAnd) return args[0] != 0 && args[1] != 0;
            if (kind == ::wolvrix::lib::dialect::grh::op::logicOr) return args[0] != 0 || args[1] != 0;
        }
        if (kind == ::wolvrix::lib::dialect::grh::op::mux && operands.size() == 3)
            return (args[0] ? args[1] : args[2]) & mask(width);
        if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic && operands.size() == 1)
        {
            const auto start = core::readAttribute<int64_t>(graph_, producer, "sliceStart");
            const auto end = core::readAttribute<int64_t>(graph_, producer, "sliceEnd");
            if (start && end && *start >= 0 && *end >= *start && *end < 64)
                return (args[0] >> *start) & mask(static_cast<int32_t>(*end - *start + 1));
        }
        return std::nullopt;
    }

    const Graph& graph_;
    LogicDomain domain_;
    std::unordered_map<OperationId, const StateConversion*, OperationIdHash> states_;
    std::unordered_set<ValueId, ValueIdHash> inputs_;
    std::unordered_map<ValueId, std::optional<uint64_t>, ValueIdHash> memo_;
};

std::optional<OperationKind> convertedKind(OperationKind kind)
{
    switch (kind)
    {
    case ::wolvrix::lib::dialect::grh::op::registerWritePort: return dialect::grhsim::op::registerWritePort;
    case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort: return dialect::grhsim::op::registerWriteMaskPort;
    case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort: return dialect::grhsim::op::registerWriteArrayPort;
    case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort: return dialect::grhsim::op::registerWriteArrayMaskPort;
    case ::wolvrix::lib::dialect::grh::op::registerFillPort: return dialect::grhsim::op::registerFillPort;
    case ::wolvrix::lib::dialect::grh::op::latchWritePort: return dialect::grhsim::op::latchWritePort;
    case ::wolvrix::lib::dialect::grh::op::systemTask: return dialect::grhsim::op::systemTask;
    case ::wolvrix::lib::dialect::grh::op::systemFunction: return dialect::grhsim::op::systemFunction;
    case ::wolvrix::lib::dialect::grh::op::dpicCall: return dialect::grhsim::op::dpicCall;
    default: return std::nullopt;
    }
}

bool scalarBit(const Graph& graph, ValueId value)
{
    const auto type = graph.valueLogicalType(value);
    return type.kind == ValueType::Logic && type.width == 1 && type.shape.empty();
}

bool scalarCondition(const Graph& graph, ValueId value)
{
    const auto type = graph.valueLogicalType(value);
    return type.kind == ValueType::Logic && type.shape.empty();
}

ValueId constant(Graph& graph, const LogicalType& type, std::string literal)
{
    const auto value = graph.createTemporaryValue(type);
    const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
    graph.addResult(operation, value);
    graph.setAttr(operation, "constValue", std::move(literal));
    return value;
}

// Conversion synthesizes a small number of helper operations (edge detectors,
// reductions, views and joins).  Keep their source identity in the compact
// SemanticTree pools instead of manufacturing source-name strings for every
// helper.  Operation identities and result-value identities are transferred
// together because later GRH passes may retain either row independently.
void inheritSemantic(Graph& graph, OperationId targetOperation, ValueId targetValue,
                     std::initializer_list<OperationId> sourceOperations,
                     std::initializer_list<ValueId> sourceValues)
{
    for (const auto source : sourceOperations)
    {
        if (!source.valid()) continue;
        graph.mergeOpSemanticIds(targetOperation, source);
        if (targetValue.valid()) graph.addValueSemanticIds(targetValue, graph.opSemanticIds(source));
    }
    for (const auto source : sourceValues)
    {
        if (!source.valid()) continue;
        const auto semantics = graph.valueSemanticIds(source);
        if (semantics.empty()) continue;
        graph.addOpSemanticIds(targetOperation, semantics);
        // The operation update can reallocate the shared semantic pool.
        if (targetValue.valid()) graph.addValueSemanticIds(targetValue, graph.valueSemanticIds(source));
    }
}
} // namespace

GrhToGrhsimPass::GrhToGrhsimPass(GrhToGrhsimOptions options)
    : core::Pass("grh-to-grhsim", "grh-to-grhsim", "Convert simulation ops on the unpartitioned GRH graph"),
      options_(std::move(options))
{}

core::PassResult GrhToGrhsimPass::run()
{
    core::PassResult result;
    Graph* graph = nullptr;
    const bool phaseTiming = core::generationFlag("phase-timing");
    const auto timingStart = std::chrono::steady_clock::now();
    auto previousPhase = timingStart;
    const auto phase = [&](const char* name) {
        if (!phaseTiming) return;
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - previousPhase).count();
        const auto total = std::chrono::duration_cast<std::chrono::milliseconds>(now - timingStart).count();
        std::fprintf(stderr, "[grh-to-grhsim-phase] phase=%s elapsed_ms=%lld total_ms=%lld operations=%zu values=%zu\n",
                     name, static_cast<long long>(elapsed), static_cast<long long>(total),
                     graph ? graph->operations().size() : 0, graph ? graph->values().size() : 0);
        previousPhase = now;
    };
    try
    {
        const auto domain = options_.logicDomain;
        if (domain != LogicDomain::TwoState && domain != LogicDomain::FourState)
            throw std::invalid_argument("Unknown logic domain");
        std::string top = options_.top;
        if (top.empty())
        {
            if (design().topGraphs().size() != 1)
                throw std::invalid_argument("Select exactly one top graph with -top");
            top = design().topGraphs()[0];
        }
        graph = design().findGraph(top);
        if (!graph) throw std::invalid_argument("Top graph does not exist: " + top);
        if (const auto stage = simulationStage(*graph); !stage.empty())
        {
            if (stage != "converted" ||
                graph->metadata("grhsim.logicDomain") != std::optional<AttributeValue>(std::string(toString(domain))))
                throw std::invalid_argument("Conversion requires a base graph or matching converted checkpoint");
            if (const auto problem = verifyGraph(*graph); !problem.empty()) throw std::invalid_argument(problem);
            for (const auto op : graph->operations())
                if (const auto problem = verifyOpDefinition(*graph, op); !problem.empty())
                    throw std::invalid_argument(problem);
            return result;
        }
        phase("preverify-start");
        core::PassManager verifier;
        verifier.addPass(std::make_unique<GrhVerifyPass>());
        if (!verifier.run(design(), diags()).success) {
            phase("preverify-failed");
            return {false, true, {}};
        }
        phase("preverify-done");

        // Preflight all source contracts before changing types or operations.
        const std::vector<OperationId> operations(graph->operations().begin(), graph->operations().end());
        std::unordered_map<OperationId, ValueType, OperationIdHash> readKinds;
        for (const auto op : operations)
        {
            const auto kind = graph->opKind(op);
            const auto* descriptor = findOpDefinition(kind);
            if (!descriptor || descriptor->dialect != "grh" || graph->opAttrRange(op).find(kPartition))
                throw std::invalid_argument("Expected an unpartitioned base GRH graph");
            if (graph->opAttrRange(op).find(dialect::grhsim::kLiteralFormat))
                throw std::invalid_argument("Base GRH must not carry grhsim.literalFormat");
            if (kind == ::wolvrix::lib::dialect::grh::op::instance || kind == ::wolvrix::lib::dialect::grh::op::blackbox ||
                kind == ::wolvrix::lib::dialect::grh::op::xmrRead || kind == ::wolvrix::lib::dialect::grh::op::xmrWrite)
                throw std::invalid_argument("grh-to-grhsim requires a fully expanded top graph");
            if (::wolvrix::lib::dialect::grh::isRegisterReadPortKind(kind) || kind == ::wolvrix::lib::dialect::grh::op::latchReadPort)
            {
                const auto target = graph->findOperation(core::readAttribute<std::string>(*graph, op,
                    kind == ::wolvrix::lib::dialect::grh::op::latchReadPort ? "latchSymbol" : "regSymbol").value());
                const auto valueKind = graph->valueType(graph->opResults(op)[0]);
                const auto [it, inserted] = readKinds.emplace(target, valueKind);
                if (!inserted && it->second != valueKind)
                    throw std::invalid_argument("State readers disagree on the value kind");
            }
        }
        phase("operation-contracts-done");
        std::vector<StateConversion> states;
        for (const auto op : operations)
        {
            const auto kind = graph->opKind(op);
            if (kind != ::wolvrix::lib::dialect::grh::op::registerDecl && kind != ::wolvrix::lib::dialect::grh::op::latch) continue;
            auto type = ::wolvrix::lib::dialect::grh::stateLogicalType(*graph, op);
            if (!graph->getOperation(op).attr("valueType") && readKinds.contains(op)) type.kind = readKinds.at(op);
            if (type.kind == ValueType::Logic) type.domain = domain;
            type = type.normalized();
            auto init = ::wolvrix::lib::dialect::grh::stateInitSpec(*graph, op);
            ::wolvrix::lib::dialect::grh::validateInitSpec(type, init);
            states.push_back({op, type, std::move(init)});
        }
        phase("state-contracts-done");
        const bool singleClock = isEventFreeModel(*graph);
        EventInitialValue initial(*graph, states, domain);
        std::vector<OpConversion> conversions;
        std::unordered_map<std::string, std::unordered_set<int64_t>> usedWriterOrders;
        for (const auto op : operations)
        {
            const auto kind = convertedKind(graph->opKind(op));
            if (!kind) continue;
            for (const auto key : {"event_edges", "TriggerSpec", "triggerMode"})
                if (graph->getOperation(op).attr(key))
                    throw std::invalid_argument("Source operation has an unsupported trigger annotation: " + std::string(key));
            if (const auto polarity = core::readAttribute<std::string>(*graph, op, "clkPolarity")) {
                const auto edges = core::readAttribute<std::vector<std::string>>(*graph, op, "eventEdge").value_or(std::vector<std::string>{});
                if ((*kind != dialect::grhsim::op::systemTask && *kind != dialect::grhsim::op::dpicCall) || edges.size() != 1 || edges[0] != *polarity)
                    throw std::invalid_argument("Call clkPolarity must agree with its single eventEdge");
            }
            OpConversion conversion{op, *kind, {}};
            const auto args = graph->opOperands(op);
            if (*kind == dialect::grhsim::op::systemTask || *kind == dialect::grhsim::op::dpicCall)
            {
                if (const auto process = core::readAttribute<std::string>(*graph, op, "procKind"); process && process->empty())
                    throw std::invalid_argument("Call process kind must not be empty");
                core::readAttribute<bool>(*graph, op, "hasTiming");
            }
            if (*kind == dialect::grhsim::op::systemFunction)
            {
                if (graph->opResults(op).size() != 1 || core::readAttribute<std::string>(*graph, op, "name").value_or("").empty())
                    throw std::invalid_argument("System function requires a name and one result");
                if (graph->getOperation(op).attr("eventEdge"))
                    throw std::invalid_argument("System function must not carry trailing events");
                ::wolvrix::lib::dialect::grh::systemFunctionEffect(*graph, op);
                for (const auto key : {"sampleId", "sampleScope"})
                    if (const auto text = core::readAttribute<std::string>(*graph, op, key); text && text->empty())
                        throw std::invalid_argument("Function sample identity/scope must not be empty");
                if (const auto scope = core::readAttribute<std::string>(*graph, op, dialect::grhsim::kHierScope);
                    scope && scope->empty())
                    throw std::invalid_argument("System function hierScope must not be empty");
            }
            else if (*kind != dialect::grhsim::op::latchWritePort)
            {
                const auto edges = core::readAttribute<std::vector<std::string>>(*graph, op, "eventEdge").value_or(std::vector<std::string>{});
                if (edges.size() >= args.size() || !scalarCondition(*graph, args[0]))
                    throw std::invalid_argument("Malformed event consumer operands or condition: " +
                        std::string(graph->getOperation(op).symbolText()) + " (" + std::string(toString(graph->opKind(op))) +
                        ", operands=" + std::to_string(args.size()) + ", events=" + std::to_string(edges.size()) +
                        (args.empty() ? ")" : ", condition=" + std::string(toString(graph->valueType(args[0]))) +
                        "[" + std::to_string(graph->valueWidth(args[0])) + "])"));
                if (dialect::grhsim::isWriter(*kind) && edges.empty()) throw std::invalid_argument("Clocked writer has no events");
                conversion.exempt = core::readAttribute<bool>(*graph, op, "firrtl.eventExempt").value_or(false);
                if (conversion.exempt != (singleClock && !edges.empty()))
                    throw std::invalid_argument("Missing or unexpected FIRRTL event exemption: " + graph->operationDisplayName(op));
                if (conversion.exempt) {
                    const auto pulse = args.back();
                    const auto producer = graph->valueDef(pulse);
                    if (edges.size() != 1 || edges.front() != "posedge" || !scalarBit(*graph, pulse) ||
                        !producer || graph->opKind(producer) != dialect::grh::op::constant || initial.eval(pulse) != 1)
                        throw std::invalid_argument("Expected a constant-one exempt event slot: " + graph->operationDisplayName(op));
                }
                for (std::size_t i = 0; !conversion.exempt && i < edges.size(); ++i)
                {
                    const auto event = args[args.size() - edges.size() + i];
                    if (!scalarBit(*graph, event) || (edges[i] != "posedge" && edges[i] != "negedge" && edges[i] != "both"))
                        throw std::invalid_argument("Event requires a scalar bit and posedge/negedge/both");
                    const auto bits = initial.eval(event);
                    conversion.events.push_back({event, edges[i], bits && (*bits & 1) ? "1'h1" : "1'h0", !bits});
                }
                if (*kind == dialect::grhsim::op::systemTask && (!graph->opResults(op).empty() ||
                    core::readAttribute<std::string>(*graph, op, "name").value_or("").empty()))
                    throw std::invalid_argument("System task requires a name and no results");
                if (*kind == dialect::grhsim::op::systemTask) {
                    if (const auto scope = core::readAttribute<std::string>(*graph, op, dialect::grhsim::kHierScope);
                        scope && scope->empty())
                        throw std::invalid_argument("System task hierScope must not be empty");
                }
                if (*kind == dialect::grhsim::op::systemTask && args.size() > edges.size() + 1 &&
                    core::readAttribute<std::string>(*graph, op, "name") == "write" &&
                    core::readAttribute<std::string>(*graph, op, "firrtl.effectKind") == "printf")
                {
                    const auto format = args[1];
                    const auto type = graph->valueLogicalType(format);
                    const auto producer = graph->valueDef(format);
                    if (type.kind == ValueType::String && type.shape.empty() && producer &&
                        graph->opKind(producer) == ::wolvrix::lib::dialect::grh::op::constant &&
                        graph->opOperands(producer).empty() && graph->opResults(producer).size() == 1)
                    {
                        conversion.literalFormat = core::readAttribute<std::string>(*graph, producer, "constValue").value();
                        conversion.literalFormatValue = format;
                    }
                }
                if (*kind == dialect::grhsim::op::dpicCall) {
                    if (const auto problem = dialect::grhsim::verifyDpiSignature(*graph, op, 1, edges.size(), true); !problem.empty())
                        throw std::invalid_argument(problem);
                    const auto imported = graph->findOperation(core::readAttribute<std::string>(*graph, op, "targetImportSymbol").value());
                    const auto directions = core::readAttribute<std::vector<std::string>>(*graph, imported, "argsDirection").value_or(std::vector<std::string>{});
                    const auto signs = core::readAttribute<std::vector<bool>>(*graph, imported, "argsSigned").value_or(std::vector<bool>{});
                    std::size_t input = 1;
                    for (const std::string_view direction : {"input", "inout"})
                        for (std::size_t i = 0; i < directions.size(); ++i) {
                            if (directions[i] != direction) continue;
                            auto type = graph->valueLogicalType(args[input]);
                            if (type.kind == ValueType::Logic && type.isSigned != signs[i]) {
                                type.isSigned = signs[i]; type.domain = domain;
                                conversion.inputViews.emplace_back(input, std::move(type));
                            }
                            ++input;
                        }
                }
            }
            else if (args.empty() || !scalarCondition(*graph, args[0]))
                throw std::invalid_argument("Latch writer requires a scalar Logic enable");
            if (dialect::grhsim::isWriter(*kind))
            {
                const auto target = core::readAttribute<std::string>(*graph, op,
                    *kind == dialect::grhsim::op::latchWritePort ? "latchSymbol" : "regSymbol").value();
                auto& used = usedWriterOrders[target];
                const auto order = core::readAttribute<int64_t>(*graph, op, "writerOrder");
                if (!order || *order < 0)
                    throw std::invalid_argument("Write requires a nonnegative writerOrder");
                if (!used.insert(*order).second)
                    throw std::invalid_argument("Duplicate writerOrder for state '" + target + "'");
                conversion.writerOrder = *order;
            }
            conversions.push_back(std::move(conversion));
        }
        phase("event-contracts-done");
        std::vector<std::pair<OperationId, std::string>> constants;
        for (const auto op : operations)
            if (graph->opKind(op) == ::wolvrix::lib::dialect::grh::op::constant && graph->opResults(op).size() == 1)
            {
                const auto value = graph->opResults(op)[0];
                if (graph->valueType(value) == ValueType::Logic)
                    constants.emplace_back(op, projectLiteral(core::readAttribute<std::string>(*graph, op, "constValue").value(),
                        graph->valueWidth(value), graph->valueSigned(value), domain));
            }
        phase("constant-literals-prepared");
        std::unordered_set<ValueId, ValueIdHash> inputs;
        for (const auto& port : graph->inoutPorts()) inputs.insert(port.in);
        std::vector<ValueId> undriven;
        for (const auto value : graph->values())
        {
            if (graph->valueDef(value) || graph->valueIsInput(value) || inputs.contains(value)) continue;
            const auto detached = graph->getValue(value);
            if (detached.users().empty() && !detached.isOutput() && !detached.isInout()) continue;
            if (domain != LogicDomain::TwoState || detached.type() != ValueType::Logic)
                throw std::invalid_argument("Referenced undriven values require explicit TwoState projection");
            undriven.push_back(value);
        }
        phase("undriven-scan-done");
        for (auto& state : states)
            if (state.type.kind == ValueType::Logic)
                for (auto& step : state.init)
                    if (step.kind == ::wolvrix::lib::dialect::grh::InitKind::Constant || (step.kind == ::wolvrix::lib::dialect::grh::InitKind::Fill && !step.random))
                        step.value = projectLiteral(step.value,
                            step.kind == ::wolvrix::lib::dialect::grh::InitKind::Fill ? state.type.leafWidth() : state.type.width,
                            state.type.isSigned, domain);

        phase("state-literals-prepared");
        result.changed = true;
        const std::vector<ValueId> values(graph->values().begin(), graph->values().end());
        for (const auto value : values)
        {
            auto type = graph->valueLogicalType(value);
            if (type.kind == ValueType::Logic) { type.domain = domain; graph->setValueLogicalType(value, type); }
        }
        phase("value-domains-updated");
        for (const auto& [op, literal] : constants) graph->setAttr(op, "constValue", literal);
        phase("constant-literals-updated");
        for (const auto& state : states)
        {
            ::wolvrix::lib::dialect::grh::setStateLogicalType(*graph, state.declaration, state.type);
            ::wolvrix::lib::dialect::grh::setStateInitSpec(*graph, state.declaration, state.init);
        }
        phase("states-updated");
        for (const auto value : undriven)
        {
            const auto op = graph->createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
            graph->addResult(op, value);
            graph->setAttr(op, "constValue", std::to_string(graph->valueWidth(value)) + "'h0");
            graph->setOpSrcLoc(op, core::detail::makeTransformSrcLoc(id(), "undriven-zero"));
            inheritSemantic(*graph, op, value, {}, {value});
        }
        phase("undriven-materialized");
        const LogicalType pulseType{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
        ValueId always;
        HelperMetadata helperMetadata;
        // Key string_views refer to the completed, immutable conversions list.
        std::unordered_map<EventKey, EventHelper, EventKeyHash> eventHelpers;
        std::unordered_map<JoinKey, EventHelper, JoinKeyHash> joinHelpers;
        struct RewriteStats {
            uint64_t originNs = 0, semanticNs = 0, descriptorNs = 0;
            uint64_t sourceOpIds = 0, sourceValueIds = 0, sourceOriginPaths = 0;
            std::size_t maxOpIds = 0, maxValueIds = 0, maxOriginPaths = 0;
            uint32_t maxOp = 0, maxValue = 0, maxOriginOp = 0;
            std::size_t events = 0, reductions = 0, views = 0, detectors = 0, joins = 0;
        } rewriteStats;
        const auto rewriteStart = std::chrono::steady_clock::now();
        const auto nsSince = [](auto start) {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count());
        };
        const auto opSource = [&](OperationId source) {
            if (!phaseTiming || !source) return std::size_t{0};
            const auto size = graph->opSemanticIds(source).size();
            rewriteStats.sourceOpIds += size;
            if (size > rewriteStats.maxOpIds) { rewriteStats.maxOpIds = size; rewriteStats.maxOp = source.index; }
            if (const auto attr = graph->opAttrRange(source).find(core::detail::kOriginModulesKey))
                if (const auto origins = attr->value().get<std::vector<std::string>>()) {
                    rewriteStats.sourceOriginPaths += origins->size();
                    if (origins->size() > rewriteStats.maxOriginPaths) {
                        rewriteStats.maxOriginPaths = origins->size(); rewriteStats.maxOriginOp = source.index;
                    }
                }
            return size;
        };
        const auto valueSource = [&](ValueId source) {
            if (!phaseTiming || !source) return std::size_t{0};
            const auto size = graph->valueSemanticIds(source).size();
            rewriteStats.sourceValueIds += size;
            if (size > rewriteStats.maxValueIds) { rewriteStats.maxValueIds = size; rewriteStats.maxValue = source.index; }
            return size;
        };
        if (phaseTiming) {
            for (const auto& conversion : conversions) {
                opSource(conversion.operation);
                for (const auto& event : conversion.events) {
                    ++rewriteStats.events; opSource(graph->valueDef(event.value)); valueSource(event.value);
                }
                if (conversion.kind != dialect::grhsim::op::systemFunction) {
                    const auto condition = graph->opOperands(conversion.operation)[0];
                    opSource(graph->valueDef(condition)); valueSource(condition);
                }
                for (const auto& [index, type] : conversion.inputViews) {
                    const auto input = graph->opOperands(conversion.operation)[index];
                    opSource(graph->valueDef(input)); valueSource(input);
                }
            }
            std::fprintf(stderr, "[grh-to-grhsim-rewrite] census conversions=%zu events=%zu op_ids_sum=%llu max_op_ids=%zu op=%u value_ids_sum=%llu max_value_ids=%zu value=%u origin_paths_sum=%llu max_origin_paths=%zu origin_op=%u\n",
                conversions.size(), rewriteStats.events, static_cast<unsigned long long>(rewriteStats.sourceOpIds),
                rewriteStats.maxOpIds, rewriteStats.maxOp, static_cast<unsigned long long>(rewriteStats.sourceValueIds),
                rewriteStats.maxValueIds, rewriteStats.maxValue, static_cast<unsigned long long>(rewriteStats.sourceOriginPaths),
                rewriteStats.maxOriginPaths, rewriteStats.maxOriginOp);
            // The census totals count pre-rewrite sources once per role. The
            // following totals count sources at each actual propagation call.
            rewriteStats.sourceOpIds = rewriteStats.sourceValueIds = rewriteStats.sourceOriginPaths = 0;
        }
        std::size_t rewriteOrdinal = 0, tracedLargeRecords = 0;
        bool traceRecord = false;
        const auto mark = [&](const char* bucket, const char* state, OperationId target) {
            if (phaseTiming && traceRecord)
                std::fprintf(stderr, "[grh-to-grhsim-rewrite] ordinal=%zu bucket=%s state=%s target=%u elapsed_ms=%llu\n",
                    rewriteOrdinal, bucket, state, target.index, static_cast<unsigned long long>(nsSince(rewriteStart) / 1000000));
        };
        const auto inheritOriginTimed = [&](OperationId target, std::initializer_list<OperationId> sources) {
            for (const auto source : sources) opSource(source);
            mark("origin", "start", target);
            const auto start = phaseTiming ? std::chrono::steady_clock::now() : rewriteStart;
            core::detail::inheritOrigin(*graph, target, sources);
            if (phaseTiming) rewriteStats.originNs += nsSince(start);
            mark("origin", "done", target);
        };
        const auto inheritSemanticTimed = [&](OperationId target, ValueId value,
                std::initializer_list<OperationId> ops, std::initializer_list<ValueId> values) {
            for (const auto source : ops) opSource(source);
            for (const auto source : values) valueSource(source);
            mark("semantic", "start", target);
            const auto start = phaseTiming ? std::chrono::steady_clock::now() : rewriteStart;
            inheritSemantic(*graph, target, value, ops, values);
            if (phaseTiming) rewriteStats.semanticNs += nsSince(start);
            mark("semantic", "done", target);
        };
        for (const auto& conversion : conversions)
        {
            const auto op = conversion.operation;
            ++rewriteOrdinal;
            traceRecord = rewriteOrdinal <= 8;
            if (phaseTiming) {
                bool largeSource = graph->opSemanticIds(op).size() > 1024;
                for (const auto& event : conversion.events) {
                    const auto source = graph->valueDef(event.value);
                    largeSource |= graph->valueSemanticIds(event.value).size() > 1024 ||
                        (source && graph->opSemanticIds(source).size() > 1024);
                }
                if (conversion.kind != dialect::grhsim::op::systemFunction) {
                    const auto value = graph->opOperands(op)[0];
                    const auto source = graph->valueDef(value);
                    largeSource |= graph->valueSemanticIds(value).size() > 1024 ||
                        (source && graph->opSemanticIds(source).size() > 1024);
                }
                for (const auto& [index, type] : conversion.inputViews) {
                    const auto value = graph->opOperands(op)[index];
                    const auto source = graph->valueDef(value);
                    largeSource |= graph->valueSemanticIds(value).size() > 1024 ||
                        (source && graph->opSemanticIds(source).size() > 1024);
                }
                // Bound verbose tracing when thousands of writers share one
                // large clock; retain periodic cumulative progress thereafter.
                if (largeSource) traceRecord |= tracedLargeRecords++ < 32;
                if (traceRecord)
                    std::fprintf(stderr, "[grh-to-grhsim-rewrite] ordinal=%zu/%zu op=%u events=%zu state=start elapsed_ms=%llu\n",
                        rewriteOrdinal, conversions.size(), op.index, conversion.events.size(),
                        static_cast<unsigned long long>(nsSince(rewriteStart) / 1000000));
            }
            if (conversion.kind != dialect::grhsim::op::systemFunction && !scalarBit(*graph, graph->opOperands(op)[0])) {
                const auto sourceCondition = graph->opOperands(op)[0];
                const auto sourceConditionDef = graph->valueDef(sourceCondition);
                const auto condition = graph->createTemporaryOperation(::wolvrix::lib::dialect::grh::op::reduceOr);
                ++rewriteStats.reductions;
                const auto bit = graph->createTemporaryValue(pulseType);
                graph->addOperand(condition, sourceCondition);
                graph->addResult(condition, bit);
                graph->replaceOperand(op, 0, bit);
                graph->setOpSrcLoc(condition, core::detail::makeTransformSrcLoc(id(), "call-condition"));
                inheritOriginTimed(condition, {op});
                inheritSemanticTimed(condition, bit, {op, sourceConditionDef}, {sourceCondition});
            }
            for (const auto& [index, type] : conversion.inputViews) {
                const auto sourceValue = graph->opOperands(op)[index];
                const auto sourceDef = graph->valueDef(sourceValue);
                const auto view = graph->createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
                ++rewriteStats.views;
                const auto value = graph->createTemporaryValue(type);
                graph->addOperand(view, sourceValue);
                graph->addResult(view, value);
                graph->replaceOperand(op, index, value);
                graph->setOpSrcLoc(view, core::detail::makeTransformSrcLoc(id(), "dpi-input-view"));
                inheritOriginTimed(view, {op});
                inheritSemanticTimed(view, value, {op, sourceDef}, {sourceValue});
            }
            ValueId fire;
            const std::size_t eventCount = conversion.exempt ? 1 : conversion.events.size();
            const auto eventStart = graph->opOperands(op).size() - eventCount;
            const auto boundaryUses = graph->semanticTree() && (!conversion.events.empty() || conversion.literalFormat)
                ? graph->semanticBoundaryUsesForOperation(op) : std::vector<SemanticBoundaryUse>{};
            for (std::size_t eventIndex = 0; eventIndex < conversion.events.size(); ++eventIndex)
            {
                const auto& event = conversion.events[eventIndex];
                const auto sourceDef = graph->valueDef(event.value);
                const EventKey key{event.value, event.edge, event.previous, event.fallback,
                                   "event-round", "unconditional"};
                const auto [eventIt, created] = eventHelpers.try_emplace(key);
                if (created) {
                    const auto detector = graph->createTemporaryOperation(dialect::grhsim::op::edgeDetect);
                    const auto pulse = graph->createTemporaryValue(pulseType);
                    ++rewriteStats.detectors;
                    graph->addOperand(detector, event.value);
                    graph->addResult(detector, pulse);
                    graph->setAttr(detector, "edge", event.edge);
                    graph->setAttr(detector, "prevInit", event.previous);
                    graph->setAttr(detector, "sampleScope", std::string(key.sampleScope));
                    graph->setAttr(detector, "historyUpdate", std::string(key.historyUpdate));
                    if (event.fallback) graph->setAttr(detector, "prevInitFallback", true);
                    graph->setOpSrcLoc(detector, core::detail::makeTransformSrcLoc(id(), "edge-detect"));
                    eventIt->second = {pulse, helperMetadata.add(detector, pulse)};
                }
                const auto& eventHelper = eventIt->second;
                helperMetadata.addOperation(eventHelper.metadata, op, true);
                helperMetadata.addOperation(eventHelper.metadata, sourceDef, true);
                helperMetadata.addValue(eventHelper.metadata, event.value);
                const auto pulse = eventHelper.pulse;
                // The raw event is now an edge-detector operand. Move its
                // exact source evidence before removing the old writer slot.
                for (auto use : boundaryUses) {
                    if (use.operandIndex != eventStart + eventIndex) continue;
                    use.user = graph->valueDef(pulse);
                    use.operandIndex = 0;
                    graph->addSemanticBoundaryUse(std::move(use));
                }
                if (fire)
                {
                    const auto [joinIt, joined] = joinHelpers.try_emplace(JoinKey{fire, pulse});
                    if (joined) {
                        const auto value = graph->createTemporaryValue(pulseType);
                        const auto join = graph->createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitOr);
                        ++rewriteStats.joins;
                        graph->addOperand(join, fire);
                        graph->addOperand(join, pulse);
                        graph->addResult(join, value);
                        joinIt->second = {value, helperMetadata.add(join, value)};
                    }
                    const auto& joinHelper = joinIt->second;
                    helperMetadata.addOperation(joinHelper.metadata, op, true);
                    // Shared pulse metadata includes other consumers. Derive
                    // this prefix's identity from its original sources only.
                    for (std::size_t prefix = 0; prefix <= eventIndex; ++prefix) {
                        const auto value = conversion.events[prefix].value;
                        helperMetadata.addOperation(joinHelper.metadata, graph->valueDef(value), false);
                        helperMetadata.addValue(joinHelper.metadata, value);
                    }
                    fire = joinHelper.pulse;
                }
                else fire = pulse;
            }
            if (conversion.kind != dialect::grhsim::op::latchWritePort && conversion.kind != dialect::grhsim::op::systemFunction)
            {
                for (std::size_t i = 0; i < eventCount; ++i)
                    graph->eraseOperand(op, graph->opOperands(op).size() - 1);
                if (conversion.literalFormat)
                {
                    const auto format = conversion.literalFormatValue;
                    inheritSemantic(*graph, op, {}, {graph->valueDef(format)}, {format});
                    graph->setAttr(op, dialect::grhsim::kLiteralFormat, *conversion.literalFormat);
                    graph->eraseOperand(op, 1);
                    // The literal is represented by a task attribute, so this
                    // boundary keeps its source without naming an operand.
                    for (auto use : boundaryUses) {
                        if (use.operandIndex != 1) continue;
                        use.operandIndex = std::numeric_limits<uint32_t>::max();
                        graph->addSemanticBoundaryUse(std::move(use));
                    }
                }
                if (!fire)
                {
                    if (!always) always = constant(*graph, pulseType, "1'h1");
                    fire = always;
                }
                graph->insertOperand(op, 0, fire);
            }
            graph->setOpKind(op, conversion.kind);
            graph->eraseAttr(op, "eventEdge");
            graph->eraseAttr(op, "clkPolarity");
            graph->eraseAttr(op, "firrtl.clockOperand");
            graph->eraseAttr(op, "firrtl.asyncResetOperand");
            graph->eraseAttr(op, "firrtl.eventExempt");
            if (dialect::grhsim::isWriter(conversion.kind)) graph->setAttr(op, "writerOrder", conversion.writerOrder);
            if (conversion.kind == dialect::grhsim::op::systemTask || conversion.kind == dialect::grhsim::op::dpicCall)
            {
                graph->setAttr(op, "eventDriven", eventCount != 0);
                if (!graph->getOperation(op).attr("procKind"))
                    graph->setAttr(op, "procKind", std::string(eventCount ? "always" : "always_comb"));
                if (!graph->getOperation(op).attr("hasTiming")) graph->setAttr(op, "hasTiming", eventCount != 0);
            }
            if (conversion.kind == dialect::grhsim::op::systemFunction)
            {
                const auto effect = ::wolvrix::lib::dialect::grh::systemFunctionEffect(*graph, op);
                graph->setAttr(op, "effect", std::string(effect));
                if (effect != "pure")
                {
                    if (!graph->getOperation(op).attr("sampleId"))
                        graph->setAttr(op, "sampleId", "grhsim.sample/" + graph->operationDisplayName(op));
                    if (!graph->getOperation(op).attr("sampleScope")) graph->setAttr(op, "sampleScope", std::string("eval"));
                }
            }
            const auto descriptorStart = phaseTiming ? std::chrono::steady_clock::now() : rewriteStart;
            if (const auto problem = verifyOpDefinition(*graph, op); !problem.empty()) throw std::invalid_argument(problem);
            if (phaseTiming) rewriteStats.descriptorNs += nsSince(descriptorStart);
            if (phaseTiming && (traceRecord || rewriteOrdinal % 4096 == 0 || rewriteOrdinal == conversions.size())) {
                const auto totalNs = nsSince(rewriteStart);
                std::fprintf(stderr, "[grh-to-grhsim-rewrite] ordinal=%zu/%zu op=%u state=done total_ms=%llu origin_ms=%llu semantic_ms=%llu descriptor_ms=%llu other_ms=%llu reductions=%zu views=%zu detectors=%zu joins=%zu op_ids_sum=%llu value_ids_sum=%llu origin_paths_sum=%llu max_op_ids=%zu max_op=%u max_value_ids=%zu max_value=%u max_origin_paths=%zu max_origin_op=%u\n",
                    rewriteOrdinal, conversions.size(), op.index, static_cast<unsigned long long>(totalNs / 1000000),
                    static_cast<unsigned long long>(rewriteStats.originNs / 1000000),
                    static_cast<unsigned long long>(rewriteStats.semanticNs / 1000000),
                    static_cast<unsigned long long>(rewriteStats.descriptorNs / 1000000),
                    static_cast<unsigned long long>((totalNs - rewriteStats.originNs - rewriteStats.semanticNs - rewriteStats.descriptorNs) / 1000000),
                    rewriteStats.reductions, rewriteStats.views, rewriteStats.detectors, rewriteStats.joins,
                    static_cast<unsigned long long>(rewriteStats.sourceOpIds), static_cast<unsigned long long>(rewriteStats.sourceValueIds),
                    static_cast<unsigned long long>(rewriteStats.sourceOriginPaths), rewriteStats.maxOpIds, rewriteStats.maxOp,
                    rewriteStats.maxValueIds, rewriteStats.maxValue, rewriteStats.maxOriginPaths, rewriteStats.maxOriginOp);
            }
        }
        phase("operation-rewrites-done");
        helperMetadata.publish(*graph);
        phase("helper-metadata-published");
        // Only retire constants whose format edge was removed here. Preserve
        // shared values, public ports and declaration/generate anchors.
        std::unordered_set<uint32_t> anchoredSymbols;
        for (const auto symbol : graph->declaredSymbols()) anchoredSymbols.insert(symbol.value);
        for (const auto& group : graph->generateGroups())
            for (const auto symbol : group.symbols) anchoredSymbols.insert(symbol.value);
        std::unordered_set<ValueId, ValueIdHash> visitedFormats;
        for (const auto& conversion : conversions)
        {
            const auto value = conversion.literalFormatValue;
            if (!conversion.literalFormat || !visitedFormats.insert(value).second ||
                !graph->valueUsers(value).empty() || graph->valueIsInput(value) ||
                graph->valueIsOutput(value) || graph->valueIsInout(value)) continue;
            const auto producer = graph->valueDef(value);
            if (anchoredSymbols.contains(graph->valueSymbol(value).value) ||
                anchoredSymbols.contains(graph->operationSymbol(producer).value) ||
                !graph->opSemanticIds(producer).empty() ||
                !graph->valueSemanticIds(value).empty() ||
                !graph->semanticBindingsForValue(value).empty() ||
                !graph->semanticBoundaryUsesForValue(value).empty()) continue;
            if (!graph->eraseOp(producer) || !graph->eraseValue(value))
                throw std::invalid_argument("Could not retire unused literal task format");
        }
        graph->setMetadata("grhsim.logicDomain", std::string(toString(domain)));
        phase("postverify-start");
        if (!verifier.run(design(), diags()).success) throw std::invalid_argument("Converted graph verification failed");
        if (const auto problem = verifyGraph(*graph); !problem.empty()) throw std::invalid_argument(problem);
        phase("postverify-done");
        // GrhSIM's legacy ABI still requires symbols, but keep temporary rows
        // symbol-free throughout conversion and all semantic propagation.  Do
        // this single bulk materialization only at the conversion boundary.
        phase("symbol-materialization-start");
        graph->materializeInternalSymbols();
        phase("symbol-materialization-done");
        // Adding previously missing, collision-free names preserves resolved
        // writer targets and the other converted-graph validation results.
        detail::rememberPartitionValidation(*graph, session(), false);
        logInfo("converted operations=" + std::to_string(conversions.size()) + " states=" + std::to_string(states.size()));
    }
    catch (const std::exception& exception)
    {
        phase("failed");
        if (graph && result.changed) markExecutionFailed(*graph, id());
        error(exception.what(), graph ? graph->symbol() : std::string{});
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform::grhsim
