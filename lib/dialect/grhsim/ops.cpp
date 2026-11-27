#include "dialect/grhsim/ops.hpp"
#include "core/detail/attribute_keys.hpp"
#include "dialect/grh/ops.hpp"

#include "slang/numeric/SVInt.h"

#include <functional>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::dialect::grhsim {
namespace {
    namespace ir = ::wolvrix::lib::core;
    using namespace ir;
    constexpr std::size_t any = std::numeric_limits<std::size_t>::max();
    template <typename T> constexpr std::size_t index = AttributeValue(T{}).index();
    bool bit(const Graph& graph, ValueId value, bool pulse = false)
    {
        const LogicalType type = graph.valueLogicalType(value);
        return type.kind == ValueType::Logic && type.width == 1 && type.shape.empty() &&
               (!pulse || (!type.isSigned && type.domain == LogicDomain::TwoState));
    }

    bool scalarTwoState(const LogicalType& type)
    {
        return type.kind == ValueType::Logic && type.domain == LogicDomain::TwoState &&
               type.shape.empty() && type.width > 0 && type.width <= 64;
    }

    std::string edgeVerifier(const Graph& graph, OperationId op)
    {
        if (!bit(graph, graph.opOperands(op)[0]) || !bit(graph, graph.opResults(op)[0], true))
            return "edgeDetect requires one scalar Logic bit and returns an unsigned TwoState bit";
        const auto edge = ir::readAttribute<std::string>(graph, op, "edge").value();
        if (edge != "posedge" && edge != "negedge" && edge != "both") return "Unknown edge mode";
        const auto initial = slang::SVInt::fromString(ir::readAttribute<std::string>(graph, op, "prevInit").value());
        if (initial.hasUnknown() && graph.valueDomain(graph.opOperands(op)[0]) == LogicDomain::TwoState)
            return "TwoState event history cannot contain X/Z";
        if (initial.getBitWidth() != 1) return "Event history must be a one-bit literal";
        if (ir::readAttribute<std::string>(graph, op, "sampleScope")->empty() ||
            ir::readAttribute<std::string>(graph, op, "historyUpdate").value() != "unconditional")
            return "edgeDetect requires a sampling scope and unconditional per-round history update";
        return {};
    }

    bool hasWriteMask(OperationKind kind)
    {
        return kind == op::writeMask || kind == op::writeArrayMask || kind == op::latchWrite;
    }

    std::string verifyRegisterNextBinding(const Graph& graph, const SemanticBinding& binding)
    {
        if (binding.role != SemanticBindingRole::RegisterNext) return {};
        const auto operands = graph.opOperands(binding.operation);
        const auto data = writerDataOperandIndex(graph.opKind(binding.operation), operands.size());
        if (!data || operands[*data] != binding.value)
            return "register-next semantic binding differs from the writer data operand";
        return {};
    }

    std::string writerVerifier(const Graph& graph, OperationId op)
    {
        const OperationKind kind = graph.opKind(op);
        const auto operands = graph.opOperands(op);
        const bool latch = kind == op::latchWrite;
        if (!latch && !isFire(graph, operands[0])) return "Clocked write fire is not an edge pulse or legal OR";
        if (!bit(graph, operands[latch ? 0 : 1])) return "Write enable must be one scalar Logic bit";
        const auto order = ir::readAttribute<int64_t>(graph, op, "writerOrder");
        if (!order || *order < 0) return "Write requires nonnegative writerOrder";
        const auto target = writerTarget(graph, op);
        const LogicalType type = grh::stateLogicalType(graph, target);
        if ((graph.opKind(target) == grh::op::latch) != latch)
            return "Writer references the wrong declaration kind";
        const bool masked = hasWriteMask(kind);
        const bool indexed = kind == op::writeArray || kind == op::writeArrayMask;
        int32_t width = type.width;
        if (indexed)
        {
            const std::size_t count = operands.size() - (masked ? 4 : 3);
            if (count < 1 || count > type.shape.size()) return "Invalid indexed write rank";
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto indexType = graph.valueLogicalType(operands[2 + i]);
                if (indexType.kind != ValueType::Logic || !indexType.shape.empty())
                    return "Array indices must be scalar Logic values";
                width /= static_cast<int32_t>(type.shape[i]);
            }
        }
        const auto data = operands[operands.size() - (masked ? 2 : 1)];
        const LogicalType dataType = graph.valueLogicalType(data);
        if (dataType.kind != type.kind || dataType.domain != type.domain)
            return "Write data kind/domain differs from the declaration";
        if (kind == op::fill)
        {
            if (type.shape.empty() || (dataType.width != type.leafWidth() && dataType.width != type.width))
                return "fill requires an array and element-width or full-width data";
        }
        else if (dataType.width != width) return "Write data width does not match the addressed state";
        if (masked)
        {
            const LogicalType mask = graph.valueLogicalType(operands.back());
            if (mask.kind != ValueType::Logic || mask.width != width || mask.domain != type.domain)
                return "Write mask must match the addressed width/domain";
        }
        return {};
    }

    std::string taskVerifier(const Graph& graph, OperationId op)
    {
        const auto operands = graph.opOperands(op);
        const bool eventDriven = ir::readAttribute<bool>(graph, op, "eventDriven").value();
        if (!isFire(graph, operands[0], !eventDriven) || !bit(graph, operands[1])) return "Invalid task fire/callCond";
        if (ir::readAttribute<std::string>(graph, op, "name")->empty()) return "Task name is empty";
        if (ir::readAttribute<std::string>(graph, op, "procKind")->empty()) return "Task process kind is empty";
        if (ir::readAttribute<std::string>(graph, op, kLiteralFormat) &&
            (ir::readAttribute<std::string>(graph, op, "name") != "write" ||
             ir::readAttribute<std::string>(graph, op, "firrtl.effectKind") != "printf"))
            return "Literal task format requires a FIRRTL printf write";
        return {};
    }

    std::string historyVerifier(const Graph& graph, OperationId op)
    {
        const auto state = writerTarget(graph, op);
        if (graph.opKind(state) != grh::op::registerDecl ||
            ir::readAttribute<std::string>(graph, state, "grhsim.history") != "output-end" ||
            !ir::readAttribute<bool>(graph, op, "grhsim.outputEnd").value_or(false))
            return "historyWrite requires an output-end history register";
        if (grh::stateLogicalType(graph, state) != graph.valueLogicalType(graph.opOperands(op)[0]))
            return "historyWrite must preserve the complete history type";
        return {};
    }

    OpEffect functionEffect(const Graph& graph, OperationId op)
    {
        return grh::systemFunctionEffect(graph, op) == "pure" ? OpEffect::Pure : OpEffect::External;
    }

    std::string functionVerifier(const Graph& graph, OperationId op)
    {
        const auto name = ir::readAttribute<std::string>(graph, op, "name").value();
        if (name.empty()) return "System function name is empty";
        const auto effect = ir::readAttribute<std::string>(graph, op, "effect").value();
        const auto expected = grh::systemFunctionEffect(graph, op);
        if (effect != expected) return "System function effect does not match its name";
        if (expected != "pure")
        {
            if (ir::readAttribute<std::string>(graph, op, "sampleId").value_or("").empty() ||
                ir::readAttribute<std::string>(graph, op, "sampleScope").value_or("").empty())
                return "Non-pure function requires sample identity and scope";
        }
        return {};
    }

    std::string dpiVerifier(const Graph& graph, OperationId op)
    {
        const auto operands = graph.opOperands(op);
        const bool eventDriven = ir::readAttribute<bool>(graph, op, "eventDriven").value();
        if (!isFire(graph, operands[0], !eventDriven) || !bit(graph, operands[1])) return "Invalid DPI fire/callCond";
        if (ir::readAttribute<std::string>(graph, op, "procKind")->empty()) return "DPI process kind is empty";
        return verifyDpiSignature(graph, op, 2);
    }

    std::string dpiSignature(const Graph& graph, OperationId op, std::size_t firstArgument,
                             std::size_t trailingEvents, bool permitInputSignViews)
    {
        const auto operands = graph.opOperands(op);
        if (trailingEvents > operands.size() || firstArgument > operands.size() - trailingEvents)
            return "DPI argument range is invalid";
        const std::size_t inputEnd = operands.size() - trailingEvents;
        const auto targetName = ir::readAttribute<std::string>(graph, op, "targetImportSymbol").value();
        const auto target = graph.findOperation(targetName);
        if (!target || graph.opKind(target) != grh::op::dpicImport) return "DPI import does not resolve";
        const auto directions = ir::readAttribute<std::vector<std::string>>(graph, target, "argsDirection").value_or(std::vector<std::string>{});
        const auto widths = ir::readAttribute<std::vector<int64_t>>(graph, target, "argsWidth").value_or(std::vector<int64_t>{});
        const auto signedness = ir::readAttribute<std::vector<bool>>(graph, target, "argsSigned").value_or(std::vector<bool>{});
        const auto names = ir::readAttribute<std::vector<std::string>>(graph, target, "argsName").value_or(std::vector<std::string>{});
        const auto kinds = ir::readAttribute<std::vector<std::string>>(graph, target, "argsType").value_or(std::vector<std::string>{});
        if (widths.size() != directions.size() || signedness.size() != directions.size() || names.size() != directions.size() ||
            (!kinds.empty() && kinds.size() != directions.size())) return "DPI metadata lengths differ";
        std::size_t input = firstArgument;
        const bool hasReturn = ir::readAttribute<bool>(graph, target, "hasReturn").value_or(false);
        if (const auto callReturn = ir::readAttribute<bool>(graph, op, "hasReturn"); callReturn && *callReturn != hasReturn)
            return "DPI call/import hasReturn differs";
        std::size_t output = hasReturn ? 1 : 0;
        const auto results = graph.opResults(op);
        if (output && results.empty()) return "DPI return result is missing";
        const auto matches = [&](ValueId value, std::string_view kind, int64_t width, bool sign, bool input = false) {
            const auto parsed = parseDpiValueType(kind);
            const auto actual = graph.valueLogicalType(value);
            return parsed && actual.kind == *parsed && actual.shape.empty() &&
                   (*parsed != ValueType::Logic || (actual.width == width &&
                    (actual.isSigned == sign || (input && permitInputSignViews))));
        };
        if (output && !matches(results[0], ir::readAttribute<std::string>(graph, target, "returnType").value_or("logic"),
                              ir::readAttribute<int64_t>(graph, target, "returnWidth").value_or(1),
                              ir::readAttribute<bool>(graph, target, "returnSigned").value_or(false)))
            return "DPI return type differs from the import";
        for (std::size_t i = 0; i < directions.size(); ++i)
            if (directions[i] != "input" && directions[i] != "output" && directions[i] != "inout")
                return "Unknown DPI argument direction";
        for (std::size_t pass = 0; pass < 4; ++pass)
        {
            // GRH groups inputs before inouts, and outputs before inout results.
            const std::string_view direction = pass == 0 ? "input" : pass == 2 ? "output" : "inout";
            const bool consumes = pass < 2;
            for (std::size_t i = 0; i < directions.size(); ++i)
            {
                if (directions[i] != direction) continue;
                const auto kind = kinds.empty() ? "logic" : kinds[i];
                if (consumes)
                {
                    if (input >= inputEnd || !matches(operands[input++], kind, widths[i], signedness[i], true))
                        return "DPI input/inout type or count differs from the import";
                }
                else if (output >= results.size() || !matches(results[output++], kind, widths[i], signedness[i]))
                    return "DPI output/inout type or count differs from the import";
            }
        }
        if (input != inputEnd || output != results.size()) return "DPI operand/result count differs from the import";
        return {};
    }

    std::string bitSelectVerifier(const Graph& graph, OperationId op)
    {
        const auto result = graph.opResults(op)[0];
        if (!scalarTwoState(graph.valueLogicalType(result))) return "bitSelect requires scalar TwoState width <=64";
        for (const ValueId operand : graph.opOperands(op))
            if (!graph.sameValueType(result, operand)) return "bitSelect operands and result must have identical full types";
        return {};
    }

    std::string priorityVerifier(const Graph& graph, OperationId op)
    {
        const auto operands = graph.opOperands(op);
        if (operands.size() % 2 == 0) return "prioritySelect requires 2N+1 operands";
        const auto count = (operands.size() - 1) / 2;
        if (!scalarTwoState(graph.valueLogicalType(graph.opResults(op)[0]))) return "Invalid prioritySelect result";
        for (std::size_t i = 0; i < operands.size(); ++i)
            if (i < count ? !bit(graph, operands[i], true) : !scalarTwoState(graph.valueLogicalType(operands[i])))
                return "Invalid prioritySelect condition or arm type";
        return {};
    }

    std::string maskedOrVerifier(const Graph& graph, OperationId op)
    {
        const LogicalType result = graph.valueLogicalType(graph.opResults(op)[0]);
        if (result.kind != ValueType::Logic || result.domain != LogicDomain::TwoState) return "maskedOr requires TwoState Logic";
        const auto operands = graph.opOperands(op);
        for (const ValueId operand : operands)
        {
            const LogicalType type = graph.valueLogicalType(operand);
            if (type.kind != ValueType::Logic || type.domain != LogicDomain::TwoState) return "maskedOr operand is not TwoState Logic";
        }
        const auto views = ir::readAttribute<std::vector<int64_t>>(graph, op, "views");
        if (!views)
        {
            if (operands.size() != 2) return "Dense maskedOr requires mask and array";
            const auto mask = graph.valueLogicalType(operands[0]);
            const auto data = graph.valueLogicalType(operands[1]);
            if (!mask.shape.empty() || mask.width < 2 || data.shape != std::vector<int64_t>{mask.width} ||
                data.width != static_cast<int64_t>(mask.width) * result.width) return "Invalid dense maskedOr geometry";
        }
        else
        {
            if (views->size() < 8 || views->size() % 4 != 0) return "maskedOr views require N>=2 four-field tuples";
            for (std::size_t i = 0; i < views->size(); i += 4)
                for (const auto field : {0u, 2u})
                {
                    const auto slot = (*views)[i + field];
                    const auto offset = (*views)[i + field + 1];
                    if (slot < 0 || static_cast<uint64_t>(slot) >= operands.size() || offset < 0 ||
                        offset > graph.valueWidth(operands[slot]) - (field == 0 ? 1 : result.width))
                        return "maskedOr view is outside its operand";
                }
        }
        return {};
    }

    constexpr AttrSchema edgeAttrs[]{{"edge", index<std::string>, true}, {"prevInit", index<std::string>, true},
        {"sampleScope", index<std::string>, true}, {"historyUpdate", index<std::string>, true}};
    constexpr AttrSchema writeAttrs[]{{"regSymbol", index<std::string>, true}, {"writerOrder", index<int64_t>, true}};
    constexpr AttrSchema latchAttrs[]{{"latchSymbol", index<std::string>, true}, {"writerOrder", index<int64_t>, true}};
    constexpr AttrSchema taskAttrs[]{{"name", index<std::string>, true}, {"procKind", index<std::string>, true},
        {"hasTiming", index<bool>, true}, {"eventDriven", index<bool>, true}, {kLiteralFormat, index<std::string>}};
    constexpr AttrSchema functionAttrs[]{{"name", index<std::string>, true}, {"effect", index<std::string>, true},
        {"sampleId", index<std::string>}, {"sampleScope", index<std::string>}, {"hasSideEffects", index<bool>}};
    constexpr AttrSchema dpiAttrs[]{{"targetImportSymbol", index<std::string>, true}, {"procKind", index<std::string>, true},
        {"hasTiming", index<bool>, true}, {"eventDriven", index<bool>, true}};
    constexpr AttrSchema maskedAttrs[]{{"views", index<std::vector<int64_t>>}};
    constexpr AttrSchema historyAttrs[]{{"regSymbol", index<std::string>, true}, {"grhsim.outputEnd", index<bool>, true}};

    class EdgeDetectDefinition final : public OpDefination {
    public:
        // History op from one event input to one fire pulse. CSE and cloning are disabled.
        // Requires the edge mode, initial history, sampling scope and history update policy.
        EdgeDetectDefinition()
            : OpDefination(op::edgeDetect, "grhsim.edgeDetect", "grhsim", OpEffect::History, false, false,
                           1, 1, 1, 1, edgeAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return edgeVerifier(graph, op);
        }
    };

    class WriteDefinition final : public OpDefination {
    public:
        // State write with no results and three operands in order (fire, enable, data).
        // CSE and cloning are disabled. The attributes specify the register and writer order.
        WriteDefinition()
            : OpDefination(op::write, "grhsim.write", "grhsim", OpEffect::WriteState, false, false,
                           3, 3, 0, 0, writeAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return writerVerifier(graph, op);
        }

        std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
        {
            return verifyRegisterNextBinding(graph, binding);
        }
    };

    class WriteMaskDefinition final : public OpDefination {
    public:
        // State write with no results and four operands in order (fire, enable, data, mask).
        // CSE and cloning are disabled. The attributes specify the register and writer order.
        WriteMaskDefinition()
            : OpDefination(op::writeMask, "grhsim.writeMask", "grhsim", OpEffect::WriteState, false, false,
                           4, 4, 0, 0, writeAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return writerVerifier(graph, op);
        }

        std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
        {
            return verifyRegisterNextBinding(graph, binding);
        }
    };

    class WriteArrayDefinition final : public OpDefination {
    public:
        // State write with no results and at least four operands (fire, enable, indices..., data).
        // CSE and cloning are disabled. The attributes specify the register and writer order.
        WriteArrayDefinition()
            : OpDefination(op::writeArray, "grhsim.writeArray", "grhsim", OpEffect::WriteState, false, false,
                           4, any, 0, 0, writeAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return writerVerifier(graph, op);
        }

        std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
        {
            return verifyRegisterNextBinding(graph, binding);
        }
    };

    class WriteArrayMaskDefinition final : public OpDefination {
    public:
        // State write with no results and at least five operands (fire, enable, indices..., data, mask).
        // CSE and cloning are disabled. The attributes specify the register and writer order.
        WriteArrayMaskDefinition()
            : OpDefination(op::writeArrayMask, "grhsim.writeArrayMask", "grhsim", OpEffect::WriteState, false, false,
                           5, any, 0, 0, writeAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return writerVerifier(graph, op);
        }

        std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
        {
            return verifyRegisterNextBinding(graph, binding);
        }
    };

    class FillDefinition final : public OpDefination {
    public:
        // Fills array state with leaf or packed data. Takes fire, enable and data and has no results.
        // CSE and cloning are disabled. The attributes specify the register and writer order.
        FillDefinition()
            : OpDefination(op::fill, "grhsim.fill", "grhsim", OpEffect::WriteState, false, false,
                           3, 3, 0, 0, writeAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return writerVerifier(graph, op);
        }

        std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
        {
            return verifyRegisterNextBinding(graph, binding);
        }
    };

    class LatchWriteDefinition final : public OpDefination {
    public:
        // Level-sensitive state write with no results and three operands (enable, data, mask).
        // CSE and cloning are disabled. The attributes specify the latch and writer order.
        LatchWriteDefinition()
            : OpDefination(op::latchWrite, "grhsim.latchWrite", "grhsim", OpEffect::WriteState, false, false,
                           3, 3, 0, 0, latchAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return writerVerifier(graph, op);
        }

        std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
        {
            return verifyRegisterNextBinding(graph, binding);
        }
    };

    class SystemTaskDefinition final : public OpDefination {
    public:
        // External call with fire, callCond and optional arguments. It has no results.
        // CSE and cloning are disabled. The attributes describe the task, process, timing and optional format.
        SystemTaskDefinition()
            : OpDefination(op::systemTask, "grhsim.systemTask", "grhsim", OpEffect::External, false, false,
                           2, any, 0, 0, taskAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return taskVerifier(graph, op);
        }
    };

    class SystemFunctionDefinition final : public OpDefination {
    public:
        // Takes any number of argument operands and returns one result. The default effect is External.
        // The effective function policy gates CSE and cloning. The attributes describe the function and sampling.
        SystemFunctionDefinition()
            : OpDefination(op::systemFunction, "grhsim.systemFunction", "grhsim", OpEffect::External, true, true,
                           0, any, 1, 1, functionAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return functionVerifier(graph, op);
        }

        OpEffect effectFor(const Graph& graph, OperationId op) const override
        {
            return functionEffect(graph, op);
        }
    };

    class DpiCallDefinition final : public OpDefination {
    public:
        // External call with fire, callCond and input/inout arguments. Results follow the import signature.
        // CSE and cloning are disabled. The attributes identify the import, process and timing.
        DpiCallDefinition()
            : OpDefination(op::dpiCall, "grhsim.dpiCall", "grhsim", OpEffect::External, false, false,
                           2, any, 0, any, dpiAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return dpiVerifier(graph, op);
        }
    };

    class BitSelectDefinition final : public OpDefination {
    public:
        // Pure bitwise select from mask, whenSet and whenClear to one result. CSE and cloning are enabled.
        // The three operand slots have fixed roles and no attributes are required.
        BitSelectDefinition()
            : OpDefination(op::bitSelect, "grhsim.bitSelect", "grhsim", OpEffect::Pure, true, true,
                           3, 3, 1, 1, {}) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return bitSelectVerifier(graph, op);
        }
    };

    class PrioritySelectDefinition final : public OpDefination {
    public:
        // Pure select with 3 to 64 conditions, their arms and one default (7 to 129 operands) for one result.
        // CSE and cloning are enabled. No attributes are required.
        PrioritySelectDefinition()
            : OpDefination(op::prioritySelect, "grhsim.prioritySelect", "grhsim", OpEffect::Pure, true, true,
                           7, 129, 1, 1, {}) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return priorityVerifier(graph, op);
        }
    };

    class HistoryWriteDefinition final : public OpDefination {
    public:
        // Output-end history update with one data operand and no results. CSE and cloning are disabled.
        // The attributes identify the history register and mark the update as output-end.
        HistoryWriteDefinition()
            : OpDefination(op::historyWrite, "grhsim.historyWrite", "grhsim", OpEffect::History, false, false,
                           1, 1, 0, 0, historyAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return historyVerifier(graph, op);
        }
    };

    class MaskedOrDefinition final : public OpDefination {
    public:
        // Pure reduction with one result. Takes a mask and data array, or at least one source operand
        // with view tuples that identify the mask and data slots and offsets. CSE and cloning are enabled.
        MaskedOrDefinition()
            : OpDefination(op::maskedOr, "grhsim.cpu.maskedOr", "grhsim", OpEffect::Pure, true, true,
                           1, any, 1, 1, maskedAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return maskedOrVerifier(graph, op);
        }
    };

    const bool registered = [] {
        static const EdgeDetectDefinition edgeDetect;
        static const WriteDefinition write;
        static const WriteMaskDefinition writeMask;
        static const WriteArrayDefinition writeArray;
        static const WriteArrayMaskDefinition writeArrayMask;
        static const FillDefinition fill;
        static const LatchWriteDefinition latchWrite;
        static const SystemTaskDefinition systemTask;
        static const SystemFunctionDefinition systemFunction;
        static const DpiCallDefinition dpiCall;
        static const BitSelectDefinition bitSelect;
        static const PrioritySelectDefinition prioritySelect;
        static const HistoryWriteDefinition historyWrite;
        static const MaskedOrDefinition maskedOr;
        const OpDefination* definitions[]{
            &edgeDetect, &write, &writeMask, &writeArray, &writeArrayMask, &fill, &latchWrite,
            &systemTask, &systemFunction, &dpiCall, &bitSelect, &prioritySelect, &historyWrite, &maskedOr
        };
        registerOpDefinations(definitions);
        constexpr std::string_view keys[]{
            "edge",
            "effect",
            "eventDriven",
            "grhsim.history",
            "historyUpdate",
            "prevInit",
            "prevInitFallback",
            "sampleId",
            "sampleScope",
            "views",
        };
        ir::detail::registerAttributeKeys(keys);
        return true;
    }();
}

bool isWriter(ir::OperationKind kind) noexcept
{
    return kind == op::write || kind == op::writeMask || kind == op::writeArray ||
           kind == op::writeArrayMask || kind == op::fill || kind == op::latchWrite;
}

std::optional<std::size_t> writerDataOperandIndex(ir::OperationKind kind, std::size_t operandCount) noexcept
{
    if (!isWriter(kind)) return std::nullopt;
    const std::size_t tail = hasWriteMask(kind) ? 2 : 1;
    if (operandCount < tail) return std::nullopt;
    return operandCount - tail;
}

bool isFire(const ir::Graph& graph, ir::ValueId value, bool allowAlways)
{
    using namespace ir;
    std::unordered_set<ValueId, ValueIdHash> visiting;
    std::unordered_map<ValueId, bool, ValueIdHash> memo;
    std::function<bool(ValueId)> visit = [&](ValueId current) {
        if (!bit(graph, current, true)) return false;
        if (const auto known = memo.find(current); known != memo.end()) return known->second;
        if (!visiting.insert(current).second) return false;
        const OperationId def = graph.valueDef(current);
        bool valid = false;
        if (def)
        {
            const OperationKind kind = graph.opKind(def);
            const auto args = graph.opOperands(def);
            if (kind == op::edgeDetect) valid = true;
            else if (kind == grh::op::constant)
            {
                const auto literal = ir::readAttribute<std::string>(graph, def, "constValue");
                if (literal)
                {
                    const auto bits = slang::SVInt::fromString(*literal).resize(1);
                    valid = !bits.hasUnknown() && (allowAlways || bits.getRawPtr()[0] == 0);
                }
            }
            else if (kind == grh::op::assign && args.size() == 1) valid = visit(args[0]);
            else if (kind == grh::op::bitOr && args.size() == 2) valid = visit(args[0]) && visit(args[1]);
        }
        visiting.erase(current);
        memo.emplace(current, valid);
        return valid;
    };
    return visit(value);
}

ir::OperationId writerTarget(const ir::Graph& graph, ir::OperationId writer)
{
    const auto key = graph.opKind(writer) == op::latchWrite ? "latchSymbol" : "regSymbol";
    const auto name = ir::readAttribute<std::string>(graph, writer, key);
    if (!name) throw std::invalid_argument("Writer has no target symbol");
    const auto target = graph.findOperation(*name);
    if (!target) throw std::invalid_argument("Writer target does not resolve: " + *name);
    return target;
}

std::optional<ir::ValueType> parseDpiValueType(std::string_view name) noexcept
{
    if (name == "bit" || name == "byte" || name == "shortint" || name == "int" ||
        name == "longint" || name == "integer" || name == "time") return ir::ValueType::Logic;
    if (name == "shortreal" || name == "realtime") return ir::ValueType::Real;
    return ir::parseValueType(name);
}

std::string verifyDpiSignature(const ir::Graph& graph, ir::OperationId call,
                               std::size_t firstArgument, std::size_t trailingEvents, bool permitInputSignViews)
{
    return dpiSignature(graph, call, firstArgument, trailingEvents, permitInputSignViews);
}

} // namespace wolvrix::lib::dialect::grhsim
