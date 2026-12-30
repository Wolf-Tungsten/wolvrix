#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace wolvrix::lib::dialect::grh {

    using namespace core;

    bool isRegisterReadPortKind(OperationKind kind) noexcept
    {
        return kind == op::registerReadPort ||
               kind == op::registerReadArrayPort;
    }

    bool isRegisterWritePortKind(OperationKind kind) noexcept
    {
        switch (kind)
        {
        case op::registerWritePort:
        case op::registerWriteMaskPort:
        case op::registerWriteArrayPort:
        case op::registerWriteArrayMaskPort:
        case op::registerFillPort:
            return true;
        default:
            return false;
        }
    }

    namespace
    {
        std::optional<std::size_t> eventEdgeAttrCount(AttrRange attrs)
        {
            const auto attr = attrs.find("eventEdge");
            if (!attr) return std::nullopt;
            const auto edges = attr->value().get<std::vector<std::string>>();
            return edges ? std::optional(edges->size()) : std::nullopt;
        }

        std::optional<std::size_t> eventEdgeAttrCount(std::span<const AttrKV> attrs)
        {
            for (const auto &attr : attrs)
            {
                if (attr.key == "eventEdge")
                {
                    if (const auto *edges = std::get_if<std::vector<std::string>>(&attr.value))
                    {
                        return edges->size();
                    }
                    return std::nullopt;
                }
            }
            return std::nullopt;
        }

        std::optional<std::size_t> firstEventOperandIndexImpl(OperationKind kind,
                                                              std::size_t operandCount,
                                                              std::optional<std::size_t> eventCount)
        {
            switch (kind)
            {
            case op::registerWritePort:
            case op::registerFillPort:
                // [updateCond, nextValue|data, events...]
                if (operandCount < 2)
                {
                    return std::nullopt;
                }
                return std::size_t{2};
            case op::registerWriteMaskPort:
            case op::latchWritePort:
                // [updateCond, nextValue, mask, events...] (latch writes carry no events)
                if (operandCount < 3)
                {
                    return std::nullopt;
                }
                return std::size_t{3};
            case op::registerWriteArrayPort:
                // [updateCond, i0..ik-1, data, events...]; k >= 1 needs >= 3 head operands
                if (!eventCount || *eventCount > operandCount || operandCount - *eventCount < 3)
                {
                    return std::nullopt;
                }
                return operandCount - *eventCount;
            case op::registerWriteArrayMaskPort:
                // [updateCond, i0..ik-1, data, mask, events...]; k >= 1 needs >= 4 head operands
                if (!eventCount || *eventCount > operandCount || operandCount - *eventCount < 4)
                {
                    return std::nullopt;
                }
                return operandCount - *eventCount;
            default:
                return std::nullopt;
            }
        }

        std::optional<std::size_t> arrayPortIndexCountImpl(OperationKind kind,
                                                           std::size_t operandCount,
                                                           std::optional<std::size_t> eventCount)
        {
            switch (kind)
            {
            case op::registerReadArrayPort:
                if (operandCount < 1)
                {
                    return std::nullopt;
                }
                return operandCount;
            case op::registerWriteArrayPort:
            case op::registerWriteArrayMaskPort:
            {
                const std::optional<std::size_t> eventStart =
                    firstEventOperandIndexImpl(kind, operandCount, eventCount);
                if (!eventStart)
                {
                    return std::nullopt;
                }
                const std::size_t fixedTail =
                    kind == op::registerWriteArrayPort ? 2 : 3;
                return *eventStart - fixedTail;
            }
            default:
                return std::nullopt;
            }
        }
    } // namespace

    std::optional<std::size_t> firstEventOperandIndex(const Operation &op)
    {
        return firstEventOperandIndexImpl(op.kind(), op.operands().size(),
                                          eventEdgeAttrCount(op.attrs()));
    }


    std::optional<std::size_t> firstEventOperandIndex(const Graph &graph, OperationId op)
    {
        return firstEventOperandIndexImpl(graph.opKind(op), graph.opOperands(op).size(),
                                          eventEdgeAttrCount(graph.opAttrRange(op)));
    }

    std::optional<std::size_t> arrayPortIndexCount(const Operation &op)
    {
        return arrayPortIndexCountImpl(op.kind(), op.operands().size(),
                                       eventEdgeAttrCount(op.attrs()));
    }


    std::optional<std::size_t> arrayPortIndexCount(const Graph &graph, OperationId op)
    {
        return arrayPortIndexCountImpl(graph.opKind(op), graph.opOperands(op).size(),
                                       eventEdgeAttrCount(graph.opAttrRange(op)));
    }

    void WriterOrder::assign(Graph& graph, OperationId op, std::string_view symbol)
    {
        if (graph.opAttrRange(op).find("writerOrder")) return;
        if (!initialized_) {
            for (const auto existing : graph.operations()) {
                if (existing == op || (!isRegisterWritePortKind(graph.opKind(existing)) &&
                    graph.opKind(existing) != op::latchWritePort)) continue;
                const auto attrs = graph.opAttrRange(existing);
                const auto order = attrs.find("writerOrder");
                if (!order) continue;
                const auto priority = order->value().get<int64_t>();
                if (!priority) continue;
                for (const auto key : {"regSymbol", "latchSymbol"}) {
                    const auto target = attrs.find(key);
                    if (!target) continue;
                    const auto state = target->value().get<std::string>();
                    if (!state) continue;
                    if (*priority == std::numeric_limits<int64_t>::max())
                        throw std::overflow_error("writerOrder exhausted for state '" + std::string(*state) + "'");
                    auto& next = nextOrders_[std::string(*state)];
                    next = std::max(next, *priority + 1);
                }
            }
            initialized_ = true;
        }
        auto& next = nextOrders_[std::string(symbol)];
        if (next == std::numeric_limits<int64_t>::max())
            throw std::overflow_error("writerOrder exhausted for state '" + std::string(symbol) + "'");
        graph.setAttr(op, "writerOrder", next);
        ++next;
    }

    ValueId createArray(Graph& graph, std::span<const ValueId> elements)
    {
        if (elements.empty())
            throw std::invalid_argument("grh.arrayCreate requires at least one element");
        const Value first = graph.getValue(elements.front());
        if (first.type() != ValueType::Logic || first.width() <= 0)
            throw std::invalid_argument("grh.arrayCreate elements must be positive-width Logic values");
        if (elements.size() > static_cast<uint64_t>(std::numeric_limits<int32_t>::max()) /
                                  static_cast<uint32_t>(first.width()))
            throw std::overflow_error("grh.arrayCreate total width exceeds int32 capacity");
        std::vector<int64_t> shape{static_cast<int64_t>(elements.size())};
        shape.insert(shape.end(), first.shape().begin(), first.shape().end());
        for (const ValueId element : elements)
        {
            const Value value = graph.getValue(element);
            if (value.logicalType() != first.logicalType()) {
                const auto describe = [&](const Value& item) {
                    std::string text = graph.valueDisplayName(item.id()) + ":" + std::string(toString(item.type())) +
                        "/" + std::to_string(item.width()) + "/" + (item.isSigned() ? "signed/" : "unsigned/") + std::string(toString(item.domain()));
                    for (const auto extent : item.shape()) text += "[" + std::to_string(extent) + "]";
                    return text;
                };
                throw std::invalid_argument("grh.arrayCreate elements must have identical full types (" + describe(first) + " versus " + describe(value) + ")");
            }
        }
        const std::vector<ValueId> inputs(elements.begin(), elements.end());
        const ValueId result = graph.createValue(static_cast<int32_t>(elements.size() * first.width()),
                                           first.isSigned(), ValueType::Logic, shape, first.domain());
        const OperationId op = graph.createOperation(op::arrayCreate);
        for (const ValueId element : inputs) graph.addOperand(op, element);
        graph.addResult(op, result);
        return result;
    }

    ValueId replaceAllUsesWithView(Graph& graph, ValueId from, ValueId to)
    {
        if (!from.valid() || !to.valid())
        {
            throw std::runtime_error("replaceAllUsesWithView: invalid value");
        }
        const std::span<const int64_t> fromShape = graph.valueShape(from);
        if (graph.sameValueType(from, to))
        {
            graph.replaceAllUses(from, to);
            return to;
        }
        if (graph.valueWidth(from) != graph.valueWidth(to))
        {
            throw std::runtime_error("replaceAllUsesWithView: width mismatch cannot be retyped");
        }
        if (graph.valueType(from) != graph.valueType(to) || graph.valueDomain(from) != graph.valueDomain(to))
        {
            throw std::runtime_error("replaceAllUsesWithView: incompatible value kinds");
        }
        // The view carries `from`'s type over `to`'s bits.
        const ValueId view = graph.createValue(graph.makeInternalValSym(), graph.valueWidth(from),
                                         graph.valueSigned(from), graph.valueType(from), fromShape, graph.valueDomain(from));
        const OperationId viewOp = graph.createOperation(op::assign, graph.makeInternalOpSym());
        graph.addOperand(viewOp, to);
        graph.addResult(viewOp, view);
        graph.setValueSemanticIds(view, graph.valueSemanticIds(from));
        graph.setOpSemanticIds(viewOp, graph.valueSemanticIds(from));
        graph.replaceAllUses(from, view);
        return view;
    }

namespace {
    // State metadata reads do not mutate the graph. Borrow the attributes
    // instead of repeatedly copying an entire declaration and its InitSpec.
    struct StateView {
        const Graph& graph;
        OperationId id;
        AttrRange attributes = graph.opAttrRange(id);
        OperationKind kind() const { return graph.opKind(id); }
    };

    template <typename T>
    std::optional<AttrValueView::Borrowed<T>> attrRef(const StateView& op, std::string_view name)
    {
        if (const auto entry = op.attributes.find(name)) {
            const auto typed = entry->value().get<T>();
            if (!typed) throw std::runtime_error("Wrong state attribute type: " + std::string(name));
            return typed;
        }
        return std::nullopt;
    }

    template <typename T>
    std::optional<T> attr(const StateView& op, std::string_view name)
    {
        if (const auto value = attrRef<T>(op, name)) {
            if constexpr (std::is_same_v<T, std::string>) return std::string(*value);
            else if constexpr (std::is_same_v<T, std::vector<int64_t>> ||
                               std::is_same_v<T, std::vector<std::string>>) return T(value->begin(), value->end());
            else return *value;
        }
        return std::nullopt;
    }

    void requireDeclaration(const StateView& operation)
    {
        if (operation.kind() != op::registerDecl && operation.kind() != op::latch)
            throw std::invalid_argument("State reference does not name a register or latch");
    }

    std::string kindName(InitKind kind)
    {
        switch (kind)
        {
        case InitKind::Constant: return "const";
        case InitKind::Fill: return "fill";
        case InitKind::Readmem: return "readmem";
        case InitKind::Random: return "random";
        case InitKind::PlusargMatch: return "plusarg-match";
        case InitKind::PlusargMiss: return "plusarg-miss";
        case InitKind::PlusargValue: return "plusarg-value";
        }
        throw std::invalid_argument("Unknown InitKind");
    }

    InitKind parseKind(std::string_view text)
    {
        if (text == "const") return InitKind::Constant;
        if (text == "fill") return InitKind::Fill;
        if (text == "readmem") return InitKind::Readmem;
        if (text == "random") return InitKind::Random;
        if (text == "plusarg-match") return InitKind::PlusargMatch;
        if (text == "plusarg-miss") return InitKind::PlusargMiss;
        if (text == "plusarg-value") return InitKind::PlusargValue;
        throw std::invalid_argument("Unknown initializer kind: " + std::string(text));
    }
}

LogicalType stateLogicalType(const Graph& graph, OperationId declaration)
{
    const StateView op{graph, declaration};
    requireDeclaration(op);
    const auto width = attr<int64_t>(op, "width");
    const auto signedness = attr<bool>(op, "isSigned");
    if (!width || *width <= 0 || !signedness)
        throw std::invalid_argument("State requires valid width and isSigned attributes");
    const auto kind = parseValueType(attrRef<std::string>(op, "valueType").value_or("logic"));
    const auto domain = parseLogicDomain(attrRef<std::string>(op, "domain").value_or("4state"));
    if (!kind || !domain) throw std::invalid_argument("Unknown state kind/domain");
    LogicalType result{*kind, *width, *signedness, *domain,
                       attr<std::vector<int64_t>>(op, "shape").value_or(std::vector<int64_t>{})};
    if (op.kind() == op::latch && !result.shape.empty())
        throw std::invalid_argument("Array latches are not supported");
    return result.normalized();
}

void setStateLogicalType(Graph& graph, OperationId declaration, const LogicalType& type)
{
    requireDeclaration({graph, declaration});
    const LogicalType normalized = type.normalized();
    if (graph.opKind(declaration) == op::latch && !normalized.shape.empty())
        throw std::invalid_argument("Array latches are not supported");
    graph.setAttr(declaration, "width", normalized.width);
    graph.setAttr(declaration, "isSigned", normalized.isSigned);
    graph.setAttr(declaration, "valueType", std::string(toString(normalized.kind)));
    graph.setAttr(declaration, "domain", std::string(toString(normalized.domain)));
    if (normalized.shape.empty()) graph.eraseAttr(declaration, "shape");
    else graph.setAttr(declaration, "shape", normalized.shape);
}

void validateInitSpec(const LogicalType& type, const InitSpec& steps)
{
    type.validate();
    if (steps.empty()) throw std::invalid_argument("State initialization must not be empty");
    const int64_t rows = type.kind == ValueType::Logic ? type.width / type.leafWidth() : 1;
    for (const InitStep& step : steps)
    {
        kindName(step.kind);
        if (step.kind == InitKind::Constant && type.width > std::numeric_limits<int32_t>::max())
            throw std::invalid_argument("Large array states require element-wise initialization");
        if (step.start && (*step.start < 0 || *step.start > rows))
            throw std::invalid_argument("Initializer start is outside the state");
        if (step.count && (*step.count < 0 || *step.count > rows - step.start.value_or(0)))
            throw std::invalid_argument("Initializer count is outside the state");
        if (step.kind == InitKind::Readmem && (type.shape.empty() || step.file.empty() ||
            (step.format != "hex" && step.format != "bin")))
            throw std::invalid_argument("readmem requires an array, a file and hex/bin format");
        if (step.kind == InitKind::Fill && type.shape.empty())
            throw std::invalid_argument("fill initializer requires an array");
        if (step.kind == InitKind::PlusargValue || step.kind == InitKind::PlusargMatch ||
            step.kind == InitKind::PlusargMiss) {
            if (!type.shape.empty() || step.start || step.count)
                throw std::invalid_argument("plusarg initialization requires scalar storage");
            if (step.kind == InitKind::PlusargValue) {
                if (step.format.size() < 2 || step.format[step.format.size() - 2] != '%')
                    throw std::invalid_argument("missing plusarg conversion");
                const std::string_view allowed = type.kind == ValueType::String ? "s" :
                    type.kind == ValueType::Real ? "efg" : "bodhxs";
                if (allowed.find(step.format.back()) == std::string_view::npos)
                    throw std::invalid_argument("incompatible plusarg conversion and destination");
            } else if (step.value.empty() && type.kind != ValueType::String) {
                throw std::invalid_argument("missing conditional plusarg literal");
            }
        }
        if ((step.kind == InitKind::Constant || (step.kind == InitKind::Fill && !step.random)) &&
            step.value.empty() && type.kind != ValueType::String)
            throw std::invalid_argument("Initializer is missing its value");
        if (step.random && step.kind != InitKind::Fill)
            throw std::invalid_argument("random flag belongs to fill initializers");
        if (step.seed && step.kind != InitKind::Random && !step.random)
            throw std::invalid_argument("Seed belongs to random initializers");
    }
}

InitSpec explicitStateInitSpec(const Graph& graph, OperationId declaration)
{
    const StateView op{graph, declaration};
    if (const auto kinds = attrRef<std::vector<std::string>>(op, "initSpecKinds"))
    {
        const auto values = attrRef<std::vector<std::string>>(op, "initSpecValues");
        const auto files = attrRef<std::vector<std::string>>(op, "initSpecFiles");
        const auto formats = attrRef<std::vector<std::string>>(op, "initSpecFormats");
        const auto starts = attrRef<std::vector<int64_t>>(op, "initSpecStarts");
        const auto counts = attrRef<std::vector<int64_t>>(op, "initSpecCounts");
        const auto seeds = attrRef<std::vector<int64_t>>(op, "initSpecSeeds");
        const auto hasSeeds = attrRef<std::vector<bool>>(op, "initSpecHasSeeds");
        const auto random = attrRef<std::vector<bool>>(op, "initSpecRandom");
        const auto n = kinds->size();
        if (!values || !files || !formats || !starts || !counts || !seeds || !hasSeeds || !random ||
            values->size() != n || files->size() != n || formats->size() != n || starts->size() != n ||
            counts->size() != n || seeds->size() != n || hasSeeds->size() != n || random->size() != n)
            throw std::invalid_argument("Incomplete typed InitSpec attributes");
        InitSpec result;
        result.reserve(n);
        for (std::size_t i = 0; i < n; ++i)
        {
            if ((*starts)[i] < -1 || (*counts)[i] < -1)
                throw std::invalid_argument("Invalid InitSpec range encoding");
            result.push_back({parseKind((*kinds)[i]), std::string((*values)[i]), std::string((*files)[i]), std::string((*formats)[i]),
                              (*starts)[i] < 0 ? std::nullopt : std::optional((*starts)[i]),
                              (*counts)[i] < 0 ? std::nullopt : std::optional((*counts)[i]),
                              (*hasSeeds)[i] ? std::optional((*seeds)[i]) : std::nullopt, (*random)[i]});
        }
        validateInitSpec(stateLogicalType(graph, declaration), result);
        return result;
    }
    for (const auto attr : op.attributes)
        if (attr.key().starts_with("initSpec"))
            throw std::invalid_argument("Incomplete typed InitSpec attributes");
    return {};
}

InitSpec stateInitSpec(const Graph& graph, OperationId declaration)
{
    auto result = explicitStateInitSpec(graph, declaration);
    const auto type = stateLogicalType(graph, declaration);
    const std::string defaultValue = type.kind == ValueType::String ? "" :
        type.kind == ValueType::Real || type.domain == LogicDomain::TwoState ? "0" : "x";
    if (result.empty())
        result.push_back({type.shape.empty() ? InitKind::Constant : InitKind::Fill, defaultValue});
    else if (result.front().kind == InitKind::PlusargMatch || result.front().kind == InitKind::PlusargMiss ||
             result.front().kind == InitKind::PlusargValue)
        result.insert(result.begin(), {InitKind::Constant, defaultValue});
    else if (!type.shape.empty())
    {
        const auto& first = result.front();
        const auto rows = type.width / type.leafWidth();
        if (first.kind == InitKind::Readmem ||
            (first.kind != InitKind::Constant &&
             (first.start.value_or(0) != 0 || first.count.value_or(rows) != rows)))
            result.insert(result.begin(), {InitKind::Fill, defaultValue});
    }
    return result;
}

void setStateInitSpec(Graph& graph, OperationId declaration, const InitSpec& steps)
{
    validateInitSpec(stateLogicalType(graph, declaration), steps);
    std::vector<std::string> kinds, values, files, formats;
    std::vector<int64_t> starts, counts, seeds;
    std::vector<bool> hasSeeds, random;
    for (const InitStep& step : steps)
    {
        kinds.push_back(kindName(step.kind));
        values.push_back(step.value);
        files.push_back(step.file);
        formats.push_back(step.format);
        starts.push_back(step.start.value_or(-1));
        counts.push_back(step.count.value_or(-1));
        seeds.push_back(step.seed.value_or(0));
        hasSeeds.push_back(step.seed.has_value());
        random.push_back(step.random);
    }
    graph.setAttr(declaration, "initSpecKinds", std::move(kinds));
    graph.setAttr(declaration, "initSpecValues", std::move(values));
    graph.setAttr(declaration, "initSpecFiles", std::move(files));
    graph.setAttr(declaration, "initSpecFormats", std::move(formats));
    graph.setAttr(declaration, "initSpecStarts", std::move(starts));
    graph.setAttr(declaration, "initSpecCounts", std::move(counts));
    graph.setAttr(declaration, "initSpecSeeds", std::move(seeds));
    graph.setAttr(declaration, "initSpecHasSeeds", std::move(hasSeeds));
    graph.setAttr(declaration, "initSpecRandom", std::move(random));
}

} // namespace wolvrix::lib::dialect::grh
