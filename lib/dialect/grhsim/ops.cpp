#include "dialect/grhsim/ops.hpp"
#include "core/detail/attribute_keys.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/packed_logic.hpp"

#include "slang/numeric/SVInt.h"

#include <bit>
#include <functional>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace wolvrix::lib::dialect::grhsim {
namespace {
    namespace ir = ::wolvrix::lib::core;
    using namespace ir;
    constexpr std::size_t any = std::numeric_limits<std::size_t>::max();
    // Older standard libraries cannot construct the string alternative at compile time.
    template <typename T, std::size_t I = 0>
    constexpr std::size_t attributeIndex() {
        if constexpr (std::is_same_v<T, std::variant_alternative_t<I, AttributeValue>>) {
            return I;
        } else {
            return attributeIndex<T, I + 1>();
        }
    }
    template <typename T> constexpr std::size_t index = attributeIndex<T>();

    bool bit(const Graph& graph, ValueId value, bool pulse = false)
    {
        const LogicalType type = graph.valueLogicalType(value);
        return type.kind == ValueType::Logic && type.width == 1 && type.shape.empty() &&
               (!pulse || (!type.isSigned && type.domain == LogicDomain::TwoState));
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
        return kind == op::registerWriteMaskPort || kind == op::registerWriteArrayMaskPort || kind == op::latchWritePort;
    }

    bool validConsumerFire(const Graph& graph, ValueId fire, bool eventDriven)
    {
        if (graph.metadata("grhsim.model") == std::optional<AttributeValue>(std::string("single-clock"))) {
            const auto producer = graph.valueDef(fire);
            if (!producer || graph.opKind(producer) != grh::op::constant || !bit(graph, fire, true)) return false;
            const auto literal = readAttribute<std::string>(graph, producer, "constValue");
            if (!literal) return false;
            const auto bits = slang::SVInt::fromString(*literal);
            return !bits.hasUnknown() && bits.getRawPtr()[0] == 1;
        }
        return isFire(graph, fire, !eventDriven);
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
        const bool latch = kind == op::latchWritePort;
        if (!latch && !validConsumerFire(graph, operands[0], true)) return "Invalid clocked write fire";
        if (!bit(graph, operands[latch ? 0 : 1])) return "Write enable must be one scalar Logic bit";
        const auto order = ir::readAttribute<int64_t>(graph, op, "writerOrder");
        if (!order || *order < 0) return "Write requires nonnegative writerOrder";
        const auto target = writerTarget(graph, op);
        const LogicalType type = grh::stateLogicalType(graph, target);
        if ((graph.opKind(target) == grh::op::latch) != latch)
            return "Writer references the wrong declaration kind";
        const bool masked = hasWriteMask(kind);
        const bool indexed = kind == op::registerWriteArrayPort || kind == op::registerWriteArrayMaskPort;
        int64_t width = type.width;
        if (indexed)
        {
            const std::size_t count = operands.size() - (masked ? 4 : 3);
            if (count < 1 || count > type.shape.size()) return "Invalid indexed write rank";
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto indexType = graph.valueLogicalType(operands[2 + i]);
                if (indexType.kind != ValueType::Logic || !indexType.shape.empty())
                    return "Array indices must be scalar Logic values";
                width /= type.shape[i];
            }
        }
        const auto data = operands[operands.size() - (masked ? 2 : 1)];
        const LogicalType dataType = graph.valueLogicalType(data);
        if (dataType.kind != type.kind || dataType.domain != type.domain)
            return "Write data kind/domain differs from the declaration";
        if (kind == op::registerFillPort)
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
        if (!validConsumerFire(graph, operands[0], eventDriven) || !bit(graph, operands[1])) return "Invalid task fire/callCond";
        if (ir::readAttribute<std::string>(graph, op, "name")->empty()) return "Task name is empty";
        if (ir::readAttribute<std::string>(graph, op, "procKind")->empty()) return "Task process kind is empty";
        if (ir::readAttribute<std::string>(graph, op, kLiteralFormat) &&
            (ir::readAttribute<std::string>(graph, op, "name") != "write" ||
             ir::readAttribute<std::string>(graph, op, "firrtl.effectKind") != "printf"))
            return "Literal task format requires a FIRRTL printf write";
        if (const auto scope = ir::readAttribute<std::string>(graph, op, kHierScope); scope && scope->empty())
            return "Task hierScope is empty";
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
        if (const auto scope = ir::readAttribute<std::string>(graph, op, kHierScope); scope && scope->empty())
            return "System function hierScope is empty";
        return {};
    }

    std::string dpiVerifier(const Graph& graph, OperationId op)
    {
        const auto operands = graph.opOperands(op);
        const bool eventDriven = ir::readAttribute<bool>(graph, op, "eventDriven").value();
        if (!validConsumerFire(graph, operands[0], eventDriven) || !bit(graph, operands[1])) return "Invalid DPI fire/callCond";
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
            if (kind == "svLogic" || kind == "svLogicVecVal") {
                if (graph.metadata("grhsim.logicDpi") != ir::AttributeValue(true) ||
                    sign || actual.domain != LogicDomain::TwoState || width < 2 || width % 2 ||
                    (kind == "svLogic" && width != 2)) return false;
            }
            if (kind == "svBitVecVal" && (width != 1 || actual.domain != LogicDomain::TwoState)) return false;
            return parsed && actual.kind == *parsed && actual.shape.empty() &&
                   (*parsed != ValueType::Logic || (actual.width == width &&
                    (actual.isSigned == sign || (input && permitInputSignViews))));
        };
        if (output) {
            const auto kind = ir::readAttribute<std::string>(graph, target, "returnType").value_or("logic");
            if (kind == "svLogicVecVal" || kind == "svBitVecVal") return "DPI vectors require output arguments";
            if (!matches(results[0], kind, ir::readAttribute<int64_t>(graph, target, "returnWidth").value_or(1),
                         ir::readAttribute<bool>(graph, target, "returnSigned").value_or(false)))
                return "DPI return type differs from the import";
        }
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

    constexpr AttrSchema edgeAttrs[]{{"edge", index<std::string>, true}, {"prevInit", index<std::string>, true},
        {"sampleScope", index<std::string>, true}, {"historyUpdate", index<std::string>, true}};
    constexpr AttrSchema writeAttrs[]{{"regSymbol", index<std::string>, true}, {"writerOrder", index<int64_t>, true}};
    constexpr AttrSchema latchAttrs[]{{"latchSymbol", index<std::string>, true}, {"writerOrder", index<int64_t>, true}};
    constexpr AttrSchema taskAttrs[]{{"name", index<std::string>, true}, {"procKind", index<std::string>, true},
        {"hasTiming", index<bool>, true}, {"eventDriven", index<bool>, true},
        {kLiteralFormat, index<std::string>}, {kHierScope, index<std::string>}};
    constexpr AttrSchema functionAttrs[]{{"name", index<std::string>, true}, {"effect", index<std::string>, true},
        {"sampleId", index<std::string>}, {"sampleScope", index<std::string>},
        {"hasSideEffects", index<bool>}, {kHierScope, index<std::string>}};
    constexpr AttrSchema dpiAttrs[]{{"targetImportSymbol", index<std::string>, true}, {"procKind", index<std::string>, true},
        {"hasTiming", index<bool>, true}, {"eventDriven", index<bool>, true}};

    constexpr AttrSchema oneHotAttrs[]{{"atMostOneHot", index<bool>, true}};

    class WordDefinition final : public OpDefination {
    public:
        WordDefinition(OperationKind kind, std::string_view name, size_t min, size_t max,
                       std::span<const AttrSchema> attrs = {})
            : OpDefination(kind, name, "grhsim", OpEffect::Pure, true, true, min, max, 1, 1, attrs) {}

        std::string verify(const Graph& graph, OperationId id) const override
        {
            const auto args = graph.opOperands(id);
            const auto out = graph.opResults(id).front();
            const auto scalar = [&](ValueId v) {
                return graph.valueType(v) == ValueType::Logic && graph.valueWidth(v) > 0 &&
                       graph.valueShape(v).empty() && graph.valueDomain(v) == LogicDomain::TwoState;
            };
            if (!scalar(out)) return "Expected a two-state scalar result";
            int64_t total = 0;
            for (auto arg : args) {
                if (!scalar(arg)) return "Expected two-state scalar operands";
                total += graph.valueWidth(arg);
            }
            if (kind == op::bitpack) {
                if (total != graph.valueWidth(out)) return "Packed width differs from sum of field widths";
            } else if (kind == op::oneHotMux) {
                if (graph.valueSigned(args.front()) || !readAttribute<bool>(graph, id, "atMostOneHot").value_or(false) ||
                    size_t(graph.valueWidth(args.front())) != args.size() - 1)
                    return "Expected one proven exclusive selector bit per data operand";
                for (auto arg : args.subspan(1))
                    if (!graph.sameValueType(out, arg)) return "Inconsistent oneHotMux data type";
            } else {
                if (graph.valueSigned(out) || graph.valueSigned(args.front())) return "Counts require unsigned values";
                const unsigned maxCount = graph.valueWidth(args.front()) - (kind != op::popcount);
                if (unsigned(graph.valueWidth(out)) < std::bit_width(maxCount)) return "Count result too narrow";
                if (kind != op::popcount && !graph.sameValueType(out, args[1]))
                    return "Empty count must have the result type";
            }
            return {};
        }
    };

    constexpr AttrSchema packedAttrs[]{{"packedOpcode", index<int64_t>, true}};

    class PackedLogicDefinition final : public OpDefination {
    public:
        PackedLogicDefinition()
            : OpDefination(op::packedLogic, "grhsim.packedLogic", "grhsim", OpEffect::Pure, true, true,
                           1, 3, 1, 1, packedAttrs) {}

        std::string verify(const Graph& graph, OperationId operation) const override
        {
            using grhsim_packed::Op;
            const auto code = ir::readAttribute<int64_t>(graph, operation, "packedOpcode").value();
            if (code < 0 || code >= static_cast<int64_t>(Op::Count)) return "Invalid packed logic opcode";
            const auto args = graph.opOperands(operation);
            const auto result = graph.opResults(operation).front();
            auto scalar = [&](ValueId v) {
                return graph.valueType(v) == ValueType::Logic && graph.valueShape(v).empty() &&
                       graph.valueDomain(v) == LogicDomain::TwoState && graph.valueWidth(v) <= 64;
            };
            if (!scalar(result) || !std::ranges::all_of(args, scalar))
                return "Packed logic requires scalar TwoState storage up to 64 bits";
            const auto opcode = static_cast<Op>(code);
            const auto width = graph.valueWidth(args.front());
            const auto out = graph.valueWidth(result);
            if (opcode != Op::Pack && width % 2) return "Incomplete packed logic bit";
            const auto valid = [&] {
                switch (opcode) {
                case Op::Pack: return args.size() == 2 && graph.valueWidth(args[1]) == width && out == 2 * width;
                case Op::Value: case Op::Mask: case Op::Known: return args.size() == 1 && out * 2 == width;
                case Op::Normalize: case Op::Invert: return args.size() == 1 && out == width;
                case Op::Select: case Op::SelectX:
                    return args.size() == 3 && width == 2 && out % 2 == 0 &&
                           graph.valueWidth(args[1]) == out && graph.valueWidth(args[2]) == out;
                case Op::Add: case Op::Sub: case Op::Mul: case Op::Xor: case Op::Xnor:
                    return args.size() == 2 && graph.valueWidth(args[1]) == width && out == width;
                case Op::Less: case Op::LessEqual: case Op::SignedLess: case Op::SignedLessEqual:
                case Op::Equal: case Op::Unequal:
                    return args.size() == 2 && graph.valueWidth(args[1]) == width && out == 2;
                case Op::ReduceXor: case Op::ReduceXnor:
                case Op::ReduceAnd: case Op::ReduceNand: case Op::ReduceOr: case Op::ReduceNor:
                    return args.size() == 1 && out == 2;
                case Op::Count: break;
                }
                return false;
            };
            return valid() ? "" : "Packed logic operand or result width mismatch";
        }
    };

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

    class RegisterWritePortDefinition final : public OpDefination {
    public:
        // State write with no results and three operands in order (fire, enable, data).
        // CSE and cloning are disabled. The attributes specify the register and writer order.
        RegisterWritePortDefinition()
            : OpDefination(op::registerWritePort, "grhsim.registerWritePort", "grhsim", OpEffect::WriteState, false, false,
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

    class RegisterWriteMaskPortDefinition final : public OpDefination {
    public:
        // State write with no results and four operands in order (fire, enable, data, mask).
        // CSE and cloning are disabled. The attributes specify the register and writer order.
        RegisterWriteMaskPortDefinition()
            : OpDefination(op::registerWriteMaskPort, "grhsim.registerWriteMaskPort", "grhsim", OpEffect::WriteState, false, false,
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

    class RegisterWriteArrayPortDefinition final : public OpDefination {
    public:
        // State write with no results and at least four operands (fire, enable, indices..., data).
        // CSE and cloning are disabled. The attributes specify the register and writer order.
        RegisterWriteArrayPortDefinition()
            : OpDefination(op::registerWriteArrayPort, "grhsim.registerWriteArrayPort", "grhsim", OpEffect::WriteState, false, false,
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

    class RegisterWriteArrayMaskPortDefinition final : public OpDefination {
    public:
        // State write with no results and at least five operands (fire, enable, indices..., data, mask).
        // CSE and cloning are disabled. The attributes specify the register and writer order.
        RegisterWriteArrayMaskPortDefinition()
            : OpDefination(op::registerWriteArrayMaskPort, "grhsim.registerWriteArrayMaskPort", "grhsim", OpEffect::WriteState, false, false,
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

    class RegisterFillPortDefinition final : public OpDefination {
    public:
        // Fills array state with leaf or packed data. Takes fire, enable and data and has no results.
        // CSE and cloning are disabled. The attributes specify the register and writer order.
        RegisterFillPortDefinition()
            : OpDefination(op::registerFillPort, "grhsim.registerFillPort", "grhsim", OpEffect::WriteState, false, false,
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

    class LatchWritePortDefinition final : public OpDefination {
    public:
        // Level-sensitive state write with no results and three operands (enable, data, mask).
        // CSE and cloning are disabled. The attributes specify the latch and writer order.
        LatchWritePortDefinition()
            : OpDefination(op::latchWritePort, "grhsim.latchWritePort", "grhsim", OpEffect::WriteState, false, false,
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

    class DpicCallDefinition final : public OpDefination {
    public:
        // External call with fire, callCond and input/inout arguments. Results follow the import signature.
        // CSE and cloning are disabled. The attributes identify the import, process and timing.
        DpicCallDefinition()
            : OpDefination(op::dpicCall, "grhsim.dpicCall", "grhsim", OpEffect::External, false, false,
                           2, any, 0, any, dpiAttrs) {}

        std::string verify(const Graph& graph, OperationId op) const override
        {
            return dpiVerifier(graph, op);
        }
    };

    const bool registered = [] {
        static const WordDefinition ctz(op::ctz, "grhsim.ctz", 2, 2);
        static const WordDefinition clz(op::clz, "grhsim.clz", 2, 2);
        static const WordDefinition popcount(op::popcount, "grhsim.popcount", 1, 1);
        static const WordDefinition oneHotMux(op::oneHotMux, "grhsim.oneHotMux", 3, any, oneHotAttrs);
        static const WordDefinition bitpack(op::bitpack, "grhsim.bitpack", 1, any);
        static const EdgeDetectDefinition edgeDetect;
        static const RegisterWritePortDefinition registerWritePort;
        static const RegisterWriteMaskPortDefinition registerWriteMaskPort;
        static const RegisterWriteArrayPortDefinition registerWriteArrayPort;
        static const RegisterWriteArrayMaskPortDefinition registerWriteArrayMaskPort;
        static const RegisterFillPortDefinition registerFillPort;
        static const LatchWritePortDefinition latchWritePort;
        static const SystemTaskDefinition systemTask;
        static const SystemFunctionDefinition systemFunction;
        static const DpicCallDefinition dpicCall;
        static const PackedLogicDefinition packedLogic;
        const OpDefination* definitions[]{
            &ctz, &clz, &popcount, &oneHotMux, &bitpack,
            &edgeDetect, &registerWritePort, &registerWriteMaskPort, &registerWriteArrayPort, &registerWriteArrayMaskPort, &registerFillPort, &latchWritePort,
            &systemTask, &systemFunction, &dpicCall, &packedLogic
        };
        registerOpDefinations(definitions);
        constexpr std::string_view keys[]{
            "edge",
            "effect",
            "eventDriven",
            "historyUpdate",
            "prevInit",
            "prevInitFallback",
            "sampleId",
            "sampleScope",
        };
        ir::detail::registerAttributeKeys(keys);
        return true;
    }();
}

bool isWriter(ir::OperationKind kind) noexcept
{
    return kind == op::registerWritePort || kind == op::registerWriteMaskPort || kind == op::registerWriteArrayPort ||
           kind == op::registerWriteArrayMaskPort || kind == op::registerFillPort || kind == op::latchWritePort;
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
    const auto key = graph.opKind(writer) == op::latchWritePort ? "latchSymbol" : "regSymbol";
    if (const auto target = graph.referencedOperation(writer, key)) return target;
    const auto name = ir::readAttribute<std::string>(graph, writer, key);
    if (!name) throw std::invalid_argument("Writer has no target symbol");
    throw std::invalid_argument("Writer target does not resolve: " + *name);
}

std::optional<ir::ValueType> parseDpiValueType(std::string_view name) noexcept
{
    if (name == "bit" || name == "byte" || name == "shortint" || name == "int" ||
        name == "longint" || name == "integer" || name == "time" ||
        name == "svLogic" || name == "svLogicVecVal" || name == "svBitVecVal") return ir::ValueType::Logic;
    if (name == "shortreal" || name == "realtime") return ir::ValueType::Real;
    return ir::parseValueType(name);
}

std::string verifyDpiSignature(const ir::Graph& graph, ir::OperationId call,
                               std::size_t firstArgument, std::size_t trailingEvents, bool permitInputSignViews)
{
    return dpiSignature(graph, call, firstArgument, trailingEvents, permitInputSignViews);
}

} // namespace wolvrix::lib::dialect::grhsim
