#include "transform/repcut_grhsim_scenarios.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <algorithm>
#include <bit>
#include <deque>
#include <stdexcept>
#include <unordered_set>

namespace wolvrix::lib::transform
{
    namespace
    {
        using core::OperationKind;
        namespace grhOp = dialect::grh::op;

        template <class T> T attr(const core::Operation &op, std::string_view name, T fallback = {})
        {
            const auto value = op.attr(name);
            if (value) if (const auto *typed = std::get_if<T>(&*value)) return *typed;
            return fallback;
        }

        const char *stateKey(OperationKind kind)
        {
            switch (kind)
            {
            case grhOp::registerReadPort:
            case grhOp::registerReadArrayPort:
            case grhOp::registerWritePort:
            case grhOp::registerWriteMaskPort:
            case grhOp::registerWriteArrayPort:
            case grhOp::registerWriteArrayMaskPort:
            case grhOp::registerFillPort: return "regSymbol";
            case grhOp::latchReadPort:
            case grhOp::latchWritePort: return "latchSymbol";
            default: return nullptr;
            }
        }

        bool isWrite(OperationKind kind)
        {
            return dialect::grh::isRegisterWritePortKind(kind) || kind == grhOp::latchWritePort;
        }

        RepcutScenarioMask delayed(RepcutScenarioMask mask, const RepcutGrhsimScenarios &scenarios)
        {
            auto result = mask & kRepcutUnknownScenario;
            mask &= ~kRepcutUnknownScenario;
            while (mask)
            {
                const auto bit = std::countr_zero(mask);
                mask &= mask - 1;
                const auto next = scenarios.afterCommit[bit];
                result |= next ? next : kRepcutUnknownScenario;
            }
            return result;
        }
    }

    RepcutGrhsimScenarioReport analyzeRepcutGrhsimScenarios(
        const core::Graph &graph, const RepcutGrhsimScenarios &scenarios)
    {
        RepcutGrhsimScenarioReport report;
        std::size_t valueCount = 0, operationCount = 0;
        for (const auto value : graph.values()) valueCount = std::max(valueCount, std::size_t(value.index) + 1);
        for (const auto id : graph.operations()) operationCount = std::max(operationCount, std::size_t(id.index) + 1);
        report.values.resize(valueCount);
        report.operations.resize(operationCount);
        report.events.resize(operationCount);
        std::vector<bool> guarded(operationCount), queued(operationCount);
        std::unordered_map<std::string, RepcutScenarioMask> stateMasks;
        std::unordered_map<core::ValueId, std::pair<RepcutGrhsimEventScenarios, bool>, core::ValueIdHash> roots;
        const auto resolve = [&](core::ValueId value) {
            if (const auto cached = roots.find(value); cached != roots.end()) return cached->second;
            const auto original = value;
            std::unordered_set<core::ValueId, core::ValueIdHash> seen;
            bool inverse = false;
            std::pair<RepcutGrhsimEventScenarios, bool> result{
                {kRepcutUnknownScenario, kRepcutUnknownScenario, kRepcutUnknownScenario}, false};
            while (seen.insert(value).second)
            {
                if (const auto event = scenarios.events.find(value); event != scenarios.events.end())
                {
                    result = {event->second, true};
                    if (inverse) std::swap(result.first.posedge, result.first.negedge);
                    break;
                }
                const auto def = graph.valueDef(value);
                if (!def.valid() || graph.valueWidth(value) != 1) break;
                const auto op = graph.getOperation(def);
                if (op.operands().size() != 1 || graph.valueWidth(op.operands()[0]) != 1 ||
                    (op.kind() != grhOp::assign && op.kind() != grhOp::bitNot &&
                     op.kind() != grhOp::logicNot)) break;
                inverse ^= op.kind() != grhOp::assign;
                value = op.operands()[0];
            }
            roots.emplace(original, result);
            return result;
        };
        for (const auto &[value, mask] : scenarios.inputs)
        {
            (void)mask;
            if (value.graph != graph.id() || !graph.valueIsInput(value))
                throw std::invalid_argument("scenario input must be a primary input of this graph");
        }
        for (const auto &[value, event] : scenarios.events)
        {
            (void)event;
            if (value.graph != graph.id() || graph.valueWidth(value) != 1)
                throw std::invalid_argument("scenario event root must be a one-bit value of this graph");
        }
        for (const auto id : graph.operations())
        {
            const auto op = graph.getOperation(id);
            if (op.kind() == grhOp::instance || op.kind() == grhOp::blackbox)
                throw std::invalid_argument("raw scenario analysis requires a flat graph");
            const auto edges = attr<std::vector<std::string>>(op, "eventEdge");
            RepcutScenarioMask mask = 0;
            if (!edges.empty())
            {
                auto start = dialect::grh::firstEventOperandIndex(op);
                if (op.kind() == grhOp::dpicCall || op.kind() == grhOp::systemTask)
                {
                    if (op.operands().size() < edges.size()) throw std::invalid_argument("invalid event operand count");
                    start = op.operands().size() - edges.size();
                }
                if (!start || *start > op.operands().size() || op.operands().size() - *start != edges.size())
                    throw std::invalid_argument("unsupported or invalid raw event operation");
                for (std::size_t i = 0; i < edges.size(); ++i)
                {
                    const auto [event, resolved] = resolve(op.operands()[*start + i]);
                    report.unresolvedEventReferences += !resolved;
                    mask |= edges[i] == "posedge" ? event.posedge :
                            edges[i] == "negedge" ? event.negedge : event.anyedge;
                }
                guarded[id.index] = true;
            }
            else if (isWrite(op.kind()))
            {
                mask = kRepcutUnknownScenario;
                guarded[id.index] = true;
            }
            report.events[id.index] = mask;
            if (isWrite(op.kind()))
            {
                const auto key = attr<std::string>(op, stateKey(op.kind()));
                if (key.empty()) throw std::invalid_argument("raw state write has no storage identity");
                stateMasks[key] |= delayed(mask, scenarios);
            }
        }
        std::deque<core::OperationId> pending;
        const auto enqueue = [&](core::OperationId id) {
            if (!queued[id.index]) { queued[id.index] = true; pending.push_back(id); }
        };
        for (const auto value : graph.values())
        {
            if (graph.valueIsInput(value))
            {
                const auto input = scenarios.inputs.find(value);
                report.values[value.index] = input == scenarios.inputs.end() ? kRepcutUnknownScenario : input->second;
            }
            else if (!graph.valueDef(value).valid()) report.values[value.index] = kRepcutUnknownScenario;
        }
        for (const auto id : graph.operations()) enqueue(id);
        while (!pending.empty())
        {
            const auto id = pending.front(); pending.pop_front(); queued[id.index] = false;
            ++report.worklistVisits;
            const auto op = graph.getOperation(id);
            const auto kind = op.kind();
            RepcutScenarioMask mask = 0;
            if (guarded[id.index]) mask = report.events[id.index];
            else if (kind != grhOp::constant && kind != grhOp::registerDecl &&
                     kind != grhOp::latch && kind != grhOp::dpicImport)
            {
                for (const auto operand : op.operands()) mask |= report.values[operand.index];
                if (const auto *key = stateKey(kind)) mask |= stateMasks[attr<std::string>(op, key)];
                if (kind == grhOp::dpicCall || kind == grhOp::systemTask ||
                    (kind == grhOp::systemFunction && attr<bool>(op, "hasSideEffects")))
                    mask |= kRepcutUnknownScenario;
            }
            report.operations[id.index] = mask;
            for (const auto result : op.results())
            {
                const auto added = mask & ~report.values[result.index];
                if (!added) continue;
                report.values[result.index] |= added;
                const auto value = graph.getValue(result);
                for (const auto &user : value.users()) enqueue(user.operation);
            }
        }
        return report;
    }
}
