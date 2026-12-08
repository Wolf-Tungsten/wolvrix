#include "comb_lane_pack_accumulate.hpp"

#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_map>

namespace wolvrix::lib::transform::detail {
namespace {

using namespace core;
namespace grh = dialect::grh;
namespace op = grh::op;

using Values = std::unordered_set<ValueId, ValueIdHash>;
using Operations = std::unordered_set<OperationId, OperationIdHash>;

constexpr std::size_t maxLeaves = 8;
constexpr std::size_t maxConeOps = 256;

std::size_t eventCount(const Graph& graph, OperationId operation) {
    const auto attr = graph.opAttrRange(operation).find("eventEdge");
    const auto edges = attr ? attr->value().get<std::vector<std::string>>() : std::nullopt;
    return edges ? edges->size() : 0;
}

bool allOnes(const Graph& graph, ValueId value, int32_t width) {
    if (!value || graph.valueWidth(value) != width) {
        return false;
    }
    const auto producer = graph.valueDef(value);
    if (!producer || graph.opKind(producer) != op::constant) {
        return false;
    }
    const auto attr = graph.opAttrRange(producer).find("constValue");
    const auto literal = attr ? attr->value().get<std::string>() : std::nullopt;
    if (!literal) {
        return false;
    }
    std::string compact;
    std::ranges::copy_if(*literal, std::back_inserter(compact), [](unsigned char ch) {
        return ch != '_' && !std::isspace(ch);
    });
    try {
        const auto parsed = slang::SVInt::fromString(compact);
        return parsed.getBitWidth() == static_cast<slang::bitwidth_t>(width) &&
            !parsed.hasUnknown() && parsed.countOnes() == parsed.getBitWidth();
    } catch (const std::exception&) {
        return false;
    }
}

ValueId stripAssign(const Graph& graph, ValueId value) {
    // Floyd's cycle check avoids an unbounded walk on a combinational loop.
    const auto source = [&](ValueId current) -> ValueId {
        if (current) {
            const auto producer = graph.valueDef(current);
            if (producer && graph.opKind(producer) == op::assign) {
                const auto operands = graph.opOperands(producer);
                if (operands.size() == 1 && operands[0] &&
                    graph.valueWidth(operands[0]) == graph.valueWidth(current)) {
                    return operands[0];
                }
            }
        }
        return {};
    };

    auto fast = value;
    while (const auto next = source(value)) {
        value = next;
        fast = source(source(fast));
        if (fast == value) {
            return {};
        }
    }
    return value;
}

struct NextValue {
    std::size_t leaves = 0;
    ValueId increment;
    std::vector<ValueId> selects;
};

bool matchNextValue(const Graph& graph, const Values& reads, ValueId value,
                    int32_t width, std::size_t depth, NextValue& match) {
    value = stripAssign(graph, value);
    if (!value || match.leaves >= maxLeaves) {
        return false;
    }
    if (reads.contains(value)) {
        ++match.leaves;
        return true;
    }
    const auto producer = graph.valueDef(value);
    if (!producer) {
        return false;
    }
    const auto kind = graph.opKind(producer);
    const auto operands = graph.opOperands(producer);
    if (kind == op::mux && operands.size() == 3 && depth < maxLeaves) {
        match.selects.push_back(operands[0]);
        return matchNextValue(graph, reads, operands[1], width, depth + 1, match) &&
            matchNextValue(graph, reads, operands[2], width, depth + 1, match);
    }
    ++match.leaves;
    if (kind == op::constant) {
        return true;
    }
    if (kind != op::add || operands.size() != 2 || graph.valueWidth(value) != width || match.increment) {
        return false;
    }
    const bool lhsSelf = reads.contains(stripAssign(graph, operands[0]));
    const bool rhsSelf = reads.contains(stripAssign(graph, operands[1]));
    if (lhsSelf == rhsSelf) {
        return false;
    }
    match.increment = lhsSelf ? operands[1] : operands[0];
    return match.increment.valid();
}

bool pureCombinational(OperationKind kind) {
    switch (kind) {
    case op::add:
    case op::sub:
    case op::mul:
    case op::div:
    case op::mod:
    case op::eq:
    case op::ne:
    case op::caseEq:
    case op::caseNe:
    case op::wildcardEq:
    case op::wildcardNe:
    case op::lt:
    case op::le:
    case op::gt:
    case op::ge:
    case op::bitAnd:
    case op::bitOr:
    case op::bitXor:
    case op::bitXnor:
    case op::bitNot:
    case op::logicAnd:
    case op::logicOr:
    case op::logicNot:
    case op::reduceAnd:
    case op::reduceOr:
    case op::reduceXor:
    case op::reduceNor:
    case op::reduceNand:
    case op::reduceXnor:
    case op::shl:
    case op::lShr:
    case op::aShr:
    case op::mux:
    case op::assign:
    case op::concat:
    case op::replicate:
    case op::sliceStatic:
    case op::sliceDynamic:
    case op::sliceArray:
        return true;
    default:
        return false;
    }
}

bool traceUses(const Graph& graph, const Values& reads, OperationId writer, Operations& cone) {
    Values seen = reads;
    std::vector<ValueId> pending(reads.begin(), reads.end());
    while (!pending.empty()) {
        const auto value = pending.back();
        pending.pop_back();
        if (graph.valueIsOutput(value) || graph.valueIsInout(value)) {
            return false;
        }
        for (const auto& user : graph.valueUsers(value)) {
            const auto operation = user.operation;
            if (operation == writer) {
                if (user.operandIndex > 1) {
                    return false;
                }
                continue;
            }
            const auto kind = graph.opKind(operation);
            if (kind == op::systemTask) {
                const auto operands = graph.opOperands(operation);
                const auto events = eventCount(graph, operation);
                // The task guard (operand zero) and trailing events are observers.
                if (user.operandIndex == 0 || events > operands.size() ||
                    user.operandIndex >= operands.size() - events) {
                    return false;
                }
                continue;
            }
            if (!pureCombinational(kind)) {
                return false;
            }
            if (!cone.insert(operation).second) {
                continue;
            }
            if (cone.size() > maxConeOps) {
                return false;
            }
            for (auto result : graph.opResults(operation)) {
                if (seen.insert(result).second) {
                    pending.push_back(result);
                }
            }
        }
    }
    return true;
}

struct RegisterPorts {
    std::vector<ValueId> reads;
    OperationId writer;
    bool multipleWriters = false;
};

} // namespace

std::unordered_set<core::ValueId, core::ValueIdHash> findAccumulateDataRoots(const core::Graph& graph) {
    // The old packing pass ran recognition in audit mode. Keep its eligibility
    // test for all widths, including counters the eventual bank mode may skip.
    std::unordered_map<std::string_view, RegisterPorts> registers;
    for (auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if (!grh::isRegisterReadPortKind(kind) && !grh::isRegisterWritePortKind(kind)) {
            continue;
        }
        const auto target = graph.opAttrRange(operation).find("regSymbol");
        const auto symbol = target ? target->value().get<std::string>() : std::nullopt;
        if (!symbol) {
            continue;
        }
        auto& ports = registers[*symbol];
        if (kind == op::registerReadPort) {
            const auto results = graph.opResults(operation);
            ports.reads.insert(ports.reads.end(), results.begin(), results.end());
        } else if (grh::isRegisterWritePortKind(kind)) {
            ports.multipleWriters |= ports.writer.valid();
            ports.writer = operation;
        }
    }

    Values protectedRoots;
    std::unordered_map<ValueId, bool, ValueIdHash> maskCache;
    for (const auto& [symbol, ports] : registers) {
        if (ports.reads.empty() || !ports.writer || ports.multipleWriters) {
            continue;
        }
        const auto kind = graph.opKind(ports.writer);
        const bool masked = kind == op::registerWriteMaskPort;
        if (!masked && kind != op::registerWritePort) {
            continue;
        }
        const auto inputs = graph.opOperands(ports.writer);
        const auto events = eventCount(graph, ports.writer);
        if (events == 0 || inputs.size() != (masked ? 3 : 2) + events || !inputs[0] || !inputs[1]) {
            continue;
        }
        const auto width = graph.valueWidth(inputs[1]);
        if (width <= 0 || graph.valueType(inputs[1]) != ValueType::Logic ||
            !graph.valueShape(inputs[1]).empty()) {
            continue;
        }
        if (masked) {
            if (!inputs[2] || graph.valueWidth(inputs[2]) != width) {
                continue;
            }
            auto [entry, inserted] = maskCache.try_emplace(inputs[2], false);
            if (inserted) {
                entry->second = allOnes(graph, inputs[2], width);
            }
            if (!entry->second) {
                continue;
            }
        }

        // Fast shape check before allocating the read set on the large SV graphs.
        const auto root = stripAssign(graph, inputs[1]);
        if (!root) {
            continue;
        }
        const auto rootProducer = graph.valueDef(root);
        if (!rootProducer || (graph.opKind(rootProducer) != op::mux && graph.opKind(rootProducer) != op::add)) {
            continue;
        }
        const auto decl = graph.findOperation(symbol);
        if (!decl || graph.opKind(decl) != op::registerDecl || !grh::stateLogicalType(graph, decl).shape.empty()) {
            continue;
        }
        const Values reads(ports.reads.begin(), ports.reads.end());
        NextValue match;
        if (!matchNextValue(graph, reads, root, width, 0, match) || !match.increment ||
            graph.valueWidth(match.increment) != width) {
            continue;
        }
        Operations cone;
        if (!traceUses(graph, reads, ports.writer, cone)) {
            continue;
        }
        const auto dependsOnSelf = [&](ValueId value) {
            return value && (reads.contains(value) || cone.contains(graph.valueDef(value)));
        };
        if (dependsOnSelf(match.increment) || dependsOnSelf(stripAssign(graph, match.increment)) ||
            dependsOnSelf(inputs[0]) || std::ranges::any_of(match.selects, dependsOnSelf)) {
            continue;
        }
        protectedRoots.insert(inputs[1]);
    }
    return protectedRoots;
}

} // namespace wolvrix::lib::transform::detail
