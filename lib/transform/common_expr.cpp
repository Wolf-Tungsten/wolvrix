#include "transform/common_expr.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/ops.hpp"

#include "common_expr_array.hpp"
#include "common_expr_order.hpp"
#include "constant_index.hpp"
#include "core/op_definition.hpp"
#include "transform/semantic_exchange.hpp"
#include "dialect/grh/builders.hpp"
#include "ingest/node_attributes.hpp"
#include "rewrite.hpp"
#include "transform/node_evolution.hpp"

#include <algorithm>
#include <bit>
#include <compare>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <sstream>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform {
namespace {

using namespace core;

constexpr std::size_t kMinimumCommonExpressions = 5;
constexpr int32_t kBasicWidth = 256;

bool pureCandidate(const Graph& graph, OperationId op)
{
    if (!op || operationEffect(graph, op) != OpEffect::Pure ||
        graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::constant || graph.opResults(op).size() != 1)
        return false;
    const auto result = graph.opResults(op)[0];
    const auto type = graph.valueLogicalType(result);
    if (type.kind != ValueType::Logic || !type.shape.empty() ||
        graph.valueIsInput(result) || graph.valueIsOutput(result) || graph.valueIsInout(result))
        return false;
    return true;
}

void encodeAttribute(std::ostringstream& out, const AttributeValue& value)
{
    std::visit([&](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, bool>) out << (item ? "b1" : "b0");
        else if constexpr (std::is_same_v<T, int64_t>) out << "i" << item;
        else if constexpr (std::is_same_v<T, double>) out << "d" << std::bit_cast<uint64_t>(item);
        else if constexpr (std::is_same_v<T, std::string>) out << "s" << item.size() << ":" << item;
        else if constexpr (std::is_same_v<T, std::vector<bool>>) {
            out << "vb" << item.size() << ":";
            for (const bool bit : item) out << (bit ? '1' : '0');
        } else if constexpr (std::is_same_v<T, std::vector<int64_t>>) {
            out << "vi" << item.size() << ":";
            for (const auto value : item) out << value << ",";
        } else if constexpr (std::is_same_v<T, std::vector<double>>) {
            out << "vd" << item.size() << ":";
            for (const auto value : item) out << std::bit_cast<uint64_t>(value) << ",";
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
            out << "vs" << item.size() << ":";
            for (const auto& value : item) out << value.size() << ":" << value;
        }
    }, value);
}

using ExpressionId = std::size_t;

bool identityAssignment(const Graph& graph, OperationId op, bool allowNarrowedSliceReference = false)
{
    if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::assign) return false;
    const auto operands = graph.opOperands(op);
    const auto results = graph.opResults(op);
    if (operands.size() != 1 || results.size() != 1 || operands.front() == results.front() ||
        !graph.sameValueType(operands.front(), results.front()) ||
        graph.valueIsOutput(results.front()) || graph.valueIsInout(results.front())) return false;
    for (const auto attr : graph.opAttrRange(op)) {
        if (attr.key() != core::detail::kOriginModulesKey && !ingest::node::isAttribute(attr.key()) &&
            !(allowNarrowedSliceReference && attr.key() == kNarrowedSliceReference)) return false;
    }
    return true;
}

bool unnamedIdentityAssignment(const Graph& graph, OperationId op)
{
    return graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::assign && graph.opResults(op).size() == 1 &&
           graph.valueSemanticIds(graph.opResults(op).front()).empty() && identityAssignment(graph, op);
}

bool wrapsStaticProjection(const Graph& graph, OperationId op)
{
    if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::assign) return false;
    const auto operands = graph.opOperands(op);
    if (operands.size() != 1) return false;
    const auto input = operands.front();
    const auto producer = graph.valueDef(input);
    return producer && graph.opKind(producer) == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
           graph.valueSemanticIds(input).empty() && graph.semanticBindingsForValue(input).empty() &&
           identityAssignment(graph, op);
}

bool implementsNamedComputation(const Graph& graph, OperationId copy, SemanticId node)
{
    namespace op = ::wolvrix::lib::dialect::grh::op;
    // A narrowed slice can leave a marked local copy before a rebuilt slice.
    for (auto remaining = graph.operations().size();
         remaining && identityAssignment(graph, copy, /*allowNarrowedSliceReference=*/true); --remaining) {
        const auto input = graph.opOperands(copy).front();
        if (!graph.valueSemanticIds(input).empty() || !graph.semanticBindingsForValue(input).empty()) return false;
        const auto producer = graph.valueDef(input);
        if (!producer) return false;
        const auto owners = graph.opSemanticIds(producer);
        if (owners.size() != 1 || owners.front() != node) return false;
        if (graph.opKind(producer) != op::assign)
            return operationEffect(graph, producer) == OpEffect::Pure && graph.opKind(producer) != op::constant;
        copy = producer;
    }
    return false;
}

OperationId wholeScalarRegister(const Graph& graph, OperationId op)
{
    if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerReadPort || !graph.opOperands(op).empty()) return {};
    const auto results = graph.opResults(op);
    if (results.size() != 1) return {};
    const auto type = graph.valueLogicalType(results.front());
    if (type.kind != ValueType::Logic || !type.shape.empty()) return {};
    const auto symbol = readAttribute<std::string>(graph, op, "regSymbol");
    const auto storage = symbol ? graph.findOperation(*symbol) : OperationId{};
    if (!storage || graph.opKind(storage) != ::wolvrix::lib::dialect::grh::op::registerDecl || ::wolvrix::lib::dialect::grh::stateLogicalType(graph, storage) != type)
        return {};
    return storage;
}

OperationId elementRegisterStorage(const Graph& graph, OperationId op, LogicalType& type)
{
    const auto indices = graph.opOperands(op);
    const auto results = graph.opResults(op);
    if (indices.empty() || results.size() != 1) return {};
    const auto symbol = readAttribute<std::string>(graph, op, "regSymbol");
    const auto storage = symbol ? graph.findOperation(*symbol) : OperationId{};
    if (!storage || graph.opKind(storage) != ::wolvrix::lib::dialect::grh::op::registerDecl) return {};
    type = ::wolvrix::lib::dialect::grh::stateLogicalType(graph, storage);
    if (type.kind != ValueType::Logic || type.shape.size() != indices.size()) return {};
    const auto resultType = graph.valueLogicalType(results.front());
    if (!resultType.shape.empty() || resultType.kind != type.kind || resultType.width != type.leafWidth() ||
        resultType.isSigned != type.isSigned || resultType.domain != type.domain) return {};
    for (const auto index : indices)
        if (graph.valueType(index) != ValueType::Logic || !graph.valueShape(index).empty()) return {};
    return storage;
}

std::optional<ExpressionId> staticRegisterArrayOffset(const Graph& graph, OperationId op,
                                                       std::span<const int64_t> shape)
{
    const auto indices = graph.opOperands(op);
    ExpressionId offset = 0;
    for (std::size_t axis = 0; axis < indices.size(); ++axis) {
        const auto index = detail::constantIndex(graph, indices[axis]);
        const auto extent = static_cast<uint64_t>(shape[axis]);
        if (!index || *index >= extent) return std::nullopt;
        offset = offset * extent + *index;
    }
    return offset;
}

std::string opKey(const Graph& graph, OperationId op, std::span<const ExpressionId> operands,
                  const std::string* knownLiteral = nullptr)
{
    std::ostringstream out;
    const auto results = graph.opResults(op);
    if (results.size() != 1) return {};
    const auto result = results[0];
    const auto type = graph.valueLogicalType(result);
    out << "O" << static_cast<unsigned>(graph.opKind(op)) << ":"
        << static_cast<unsigned>(type.kind) << ":" << type.width << ":"
        << (type.isSigned ? 1 : 0) << ":" << static_cast<unsigned>(type.domain) << ":";
    out << type.shape.size() << ":";
    for (const auto dim : type.shape) out << dim << ",";
    std::vector<std::pair<std::string, std::string>> attrs;
    for (const auto attr : graph.opAttrRange(op)) {
        if (attr.key() == core::detail::kOriginModulesKey ||
            ingest::node::isAttribute(attr.key())) continue;
        std::ostringstream value;
        encodeAttribute(value, knownLiteral && attr.key() == "constValue"
                                   ? AttributeValue(*knownLiteral) : attr.value().toOwned());
        attrs.emplace_back(std::string(attr.key()), value.str());
    }
    std::sort(attrs.begin(), attrs.end());
    out << "A" << attrs.size() << ":";
    for (const auto& [key, value] : attrs) out << key.size() << ":" << key << value.size() << ":" << value;
    out << "P" << graph.opOperands(op).size() << ":";
    for (const auto operand : operands) out << operand << ";";
    return out.str();
}

class ExpressionInterner {
public:
    ExpressionInterner(const Graph& graph, bool skipUnnamedAssignments)
        : graph_(graph), skipUnnamedAssignments_(skipUnnamedAssignments) {}

    ExpressionId valueKey(ValueId value) {
        if (const auto found = memo_.find(value); found != memo_.end()) return found->second;
        if (!value) return identityKey(value);
        frames_.push_back({value, {}, 0, operands_.size(), false, false});
        while (!frames_.empty()) {
            auto& frame = frames_.back();
            if (!frame.entered) {
                frame.entered = true;
                active_.insert(frame.value);
                frame.op = graph_.valueDef(frame.value);
                if (skipUnnamedAssignments_ && frame.op &&
                    graph_.opKind(frame.op) == ::wolvrix::lib::dialect::grh::op::registerReadPort) {
                    finish(wholeScalarRegister(graph_, frame.op)
                               ? intern(opKey(graph_, frame.op, {}))
                               : identityKey(frame.value));
                    continue;
                }
                if (skipUnnamedAssignments_ && frame.op &&
                    graph_.opKind(frame.op) == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) {
                    LogicalType storageType;
                    if (!elementRegisterStorage(graph_, frame.op, storageType)) {
                        finish(identityKey(frame.value));
                        continue;
                    }
                    if (const auto offset = staticRegisterArrayOffset(graph_, frame.op, storageType.shape)) {
                        finish(intern(opKey(graph_, frame.op, std::span(&*offset, 1))));
                        continue;
                    }
                    frame.dynamicArrayRead = true;
                }
                if (!frame.op || graph_.opResults(frame.op).size() != 1 ||
                    graph_.opKind(frame.op) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate ||
                    (!frame.dynamicArrayRead && graph_.opKind(frame.op) != ::wolvrix::lib::dialect::grh::op::constant &&
                     operationEffect(graph_, frame.op) != OpEffect::Pure)) {
                    finish(identityKey(frame.value));
                    continue;
                }
            }
            const auto inputs = graph_.opOperands(frame.op);
            if (frame.nextOperand < inputs.size()) {
                const auto input = inputs[frame.nextOperand];
                const auto coordinate = arrayCoordinate(frame, inputs);
                if (coordinate) {
                    operands_.push_back(intern("I" + std::to_string(*coordinate)));
                    ++frame.nextOperand;
                } else if (const auto constant = comparisonConstantKey(frame.op, input)) {
                    operands_.push_back(*constant);
                    ++frame.nextOperand;
                } else if (const auto found = memo_.find(input); found != memo_.end()) {
                    operands_.push_back(found->second);
                    ++frame.nextOperand;
                } else if (!input || active_.contains(input)) {
                    // Preserve the previous cycle fallback: a back edge is
                    // keyed by ValueId without memoizing it as the value's
                    // completed expression.
                    operands_.push_back(identityKey(input));
                    ++frame.nextOperand;
                } else {
                    frames_.push_back({input, {}, 0, operands_.size(), false, false});
                }
                continue;
            }
            const auto ids = std::span<const ExpressionId>(operands_).subspan(frame.operandsBegin);
            if (frame.dynamicArrayRead)
                // A static element offset and an interned index ID are distinct key spaces.
                finish(intern("D" + opKey(graph_, frame.op, ids)));
            else if (skipUnnamedAssignments_ && (unnamedIdentityAssignment(graph_, frame.op) ||
                                                 wrapsStaticProjection(graph_, frame.op)))
                finish(ids.front());
            else
                finish(intern(opKey(graph_, frame.op, ids)));
        }
        return memo_.at(value);
    }

    ExpressionId rootKey(OperationId op, ValueId value, bool projectionWrapper) {
        if (!projectionWrapper) return valueKey(value);
        // A named projection is transparent when it feeds another node.
        // Give the wrapper its own root key so neither the slice nor an
        // assignment that consumes the wrapper can enter its group.
        const auto input = valueKey(graph_.opOperands(op).front());
        return intern("P" + opKey(graph_, op, std::span(&input, 1)));
    }

private:
    struct Frame {
        ValueId value;
        OperationId op;
        std::size_t nextOperand;
        std::size_t operandsBegin;
        bool entered;
        bool dynamicArrayRead;
    };

    const Graph& graph_;
    bool skipUnnamedAssignments_;
    // Each exact, shallow signature is owned once. Hash collisions still use
    // full string equality; child IDs encode ordered structural equivalence.
    std::unordered_map<std::string, ExpressionId> expressions_;
    std::unordered_map<ValueId, ExpressionId, ValueIdHash> memo_;
    std::unordered_set<ValueId, ValueIdHash> active_;
    std::vector<Frame> frames_;
    std::vector<ExpressionId> operands_;

    ExpressionId intern(std::string key) {
        const auto nextId = expressions_.size();
        return expressions_.try_emplace(std::move(key), nextId).first->second;
    }

    ExpressionId identityKey(ValueId value) {
        return intern("V" + std::to_string(value.index) + ":" + std::to_string(value.generation));
    }

    std::optional<ExpressionId> comparisonConstantKey(OperationId comparison, ValueId input) {
        const auto kind = graph_.opKind(comparison);
        if (kind != ::wolvrix::lib::dialect::grh::op::eq && kind != ::wolvrix::lib::dialect::grh::op::ne) return {};
        if (!input) return {};
        const auto operation = graph_.valueDef(input);
        if (!operation || graph_.opKind(operation) != ::wolvrix::lib::dialect::grh::op::constant) return {};
        const auto type = graph_.valueLogicalType(input);
        if (type.kind != ValueType::Logic || !type.shape.empty() || type.width <= 0) return {};
        const auto attr = graph_.opAttrRange(operation).find("constValue");
        const auto literal = attr ? attr->value().get<std::string>() : std::nullopt;
        if (!literal || literal->find('\'') == std::string::npos) return {};
        try {
            auto bits = slang::SVInt::fromString(*literal);
            if (bits.getBitWidth() == static_cast<uint32_t>(type.width) && !bits.hasUnknown()) {
                bits.setSigned(false);
                const auto spelling = bits.toString(slang::LiteralBase::Hex, true, bits.getBitWidth());
                return intern(opKey(graph_, operation, {}, &spelling));
            }
        } catch (const std::invalid_argument&) {
            // The ordinary expression key preserves unparsed literals.
        }
        return {};
    }

    std::optional<uint64_t> arrayCoordinate(const Frame& frame, std::span<const ValueId> inputs) const {
        if (!skipUnnamedAssignments_ || frame.nextOperand == 0 ||
            graph_.opKind(frame.op) != ::wolvrix::lib::dialect::grh::op::sliceArray)
            return std::nullopt;
        const auto shape = graph_.valueShape(inputs.front());
        const auto axis = frame.nextOperand - 1;
        const auto input = inputs[frame.nextOperand];
        if (axis >= shape.size() || !graph_.valueShape(input).empty()) return std::nullopt;
        const auto coordinate = detail::constantIndex(graph_, input);
        if (!coordinate || shape[axis] <= 0 || *coordinate >= static_cast<uint64_t>(shape[axis]))
            return std::nullopt;
        return coordinate;
    }

    void finish(ExpressionId id) {
        const auto frame = frames_.back();
        memo_.emplace(frame.value, id);
        active_.erase(frame.value);
        operands_.resize(frame.operandsBegin);
        frames_.pop_back();
    }
};

enum class NameRetention { None, WithoutSourceRank, Always };

struct Entry {
    OperationId op;
    ValueId value;
    bool multipleConsumers;
    bool retiredName = false;
    NameRetention retainName = NameRetention::None;
    bool sharedAssignment = false;
    SemanticId muxConsumer = 0;

    bool mustRetainName(bool ranked) const {
        return retainName == NameRetention::Always ||
               (!ranked && retainName == NameRetention::WithoutSourceRank);
    }
};

std::optional<SemanticId> physicalSharingOwner(const Graph& graph, const Entry& entry)
{
    SemanticId owner = 0;
    const auto accept = [&](SemanticId candidate) {
        if (owner && candidate != owner) return false;
        owner = candidate;
        return true;
    };
    if (!std::ranges::all_of(graph.opSemanticIds(entry.op), accept) ||
        !std::ranges::all_of(graph.valueSemanticIds(entry.value), accept)) return std::nullopt;
    for (const auto& binding : graph.semanticBindingsForValue(entry.value))
        if (!accept(binding.semantic)) return std::nullopt;
    return owner;
}

bool namedStateInput(const Graph& graph, OperationId read, SemanticId node)
{
    const bool arrayRead = graph.opKind(read) == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort;
    LogicalType storageType;
    const auto storage = arrayRead ? elementRegisterStorage(graph, read, storageType)
                                   : wholeScalarRegister(graph, read);
    if (!storage) return false;
    const auto storageOwners = graph.opSemanticIds(storage);
    const auto ownsStorage = [&](SemanticId owner) {
        return owner != node && std::ranges::find(storageOwners, owner) != storageOwners.end();
    };
    if (std::ranges::any_of(graph.opSemanticIds(read), ownsStorage)) return true;
    if (!arrayRead) return false;
    // FIRRTL can record the data boundary at the indexed read or at an
    // identity view of its result in the consumer.
    const auto uses = graph.semanticBoundaryUses();
    const auto value = graph.opResults(read).front();
    for (const auto row : graph.semanticBoundaryUseIndicesForNode(node)) {
        const auto& use = uses[row];
        if (use.kind != "data" || !use.user || !use.value || graph.valueDef(use.value) != use.user ||
            use.operandIndex != std::numeric_limits<uint32_t>::max() || !ownsStorage(use.source)) continue;
        auto observed = use.value;
        // A valid identity cone has at most one step per operation.
        for (auto remaining = graph.operations().size(); observed != value && remaining; --remaining) {
            const auto view = graph.valueDef(observed);
            if (!view || !identityAssignment(graph, view)) break;
            observed = graph.opOperands(view).front();
        }
        if (observed == value) return true;
    }
    return false;
}

SemanticId ordinaryNamedResult(const Graph& graph, Entry& entry,
                               std::span<const uint8_t> protectedNodes)
{
    const auto owners = graph.valueSemanticIds(entry.value);
    if (owners.size() != 1) return {};
    const auto node = owners.front();
    const auto& tree = *graph.semanticTree();
    const auto anchors = tree.anchors(node);
    if (protectedNodes[node] || anchors.size() != 1) return {};
    const auto anchor = *anchors.begin();
    const ValueId anchorValue{anchor.index, anchor.generation, graph.id()};
    const bool splitConcat = graph.valueDef(anchorValue) == entry.op &&
        graph.opKind(entry.op) == ::wolvrix::lib::dialect::grh::op::concat &&
        readAttribute<bool>(graph, entry.op, detail::kSplitConcatAnchor).value_or(false) &&
        graph.opSemanticIds(entry.op).size() == 1 &&
        graph.opSemanticIds(entry.op).front() == node;
    for (const auto member : tree.operations(node)) {
        const OperationId operation{member.index, member.generation, graph.id()};
        if (operationEffect(graph, operation) == OpEffect::Pure) {
            const auto results = graph.opResults(operation);
            const auto operationOwners = graph.opSemanticIds(operation);
            if (results.size() == 1) {
                const auto valueOwners = graph.valueSemanticIds(results.front());
                if (operationOwners.size() == 1 && operationOwners.front() == node) {
                    if (valueOwners.empty() ||
                        (valueOwners.size() == 1 && valueOwners.front() == node)) continue;
                }
                // Independently named consumers can also own the root copy.
                // It may receive uses while its original memberships stay intact.
                if (operation == entry.op && operationOwners.size() > 1 &&
                    identityAssignment(graph, operation) && valueOwners.size() == 1 &&
                    valueOwners.front() == node) {
                    entry.sharedAssignment = true;
                    continue;
                }
                if (operation == entry.op && operationOwners.size() == 2 &&
                    graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::mux && anchorValue == entry.value &&
                    std::ranges::find(operationOwners, node) != operationOwners.end()) {
                    const auto consumer = operationOwners[operationOwners.front() == node ? 1 : 0];
                    const auto users = graph.valueUsers(entry.value);
                    if (users.size() == 1 && graph.opKind(users.front().operation) == ::wolvrix::lib::dialect::grh::op::mux &&
                        users.front().operandIndex > 0) {
                        const auto userOwners = graph.opSemanticIds(users.front().operation);
                        if (userOwners.size() == 1 && userOwners.front() == consumer) {
                            entry.muxConsumer = consumer;
                            continue;
                        }
                    }
                }
                // Lowering can attach a shared intermediate to several leaf
                // Nodes. Retirement removes membership without replacing its value.
                if (operation != entry.op && operationOwners.size() > 1 &&
                    std::ranges::all_of(valueOwners, [&](SemanticId owner) {
                        return owner != node && std::ranges::find(operationOwners, owner) != operationOwners.end();
                    }) && graph.semanticBindingsForValue(results.front()).empty()) continue;
            }
            if (splitConcat && identityAssignment(graph, operation)) continue;
        }
        if (!namedStateInput(graph, operation, node)) return {};
    }
    for (const auto& binding : graph.semanticBindingsForNode(node)) {
        if (binding.role != SemanticBindingRole::Value || binding.value != entry.value ||
            binding.operation || !binding.shape.empty() || binding.sourceBitOffset != 0 ||
            binding.sourceBitWidth >= 0) return {};
    }
    // A complete source order can select a different name for write data.
    // Keep names used by the writer's enable, indices or mask.
    auto retainName = NameRetention::None;
    const auto dataUser = [&](OperationId user, uint32_t operand) {
        if (operationEffect(graph, user) == OpEffect::Pure) return true;
        const auto kind = graph.opKind(user);
        if (kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)
            return operand < graph.opOperands(user).size();
        if (!::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind)) return false;
        const auto eventStart = ::wolvrix::lib::dialect::grh::firstEventOperandIndex(graph, user);
        if (!eventStart || operand >= *eventStart) return false;
        const bool masked = kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort ||
                            kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
        if (operand != *eventStart - (masked ? 2 : 1))
            retainName = NameRetention::Always;
        else if (retainName == NameRetention::None)
            retainName = NameRetention::WithoutSourceRank;
        return true;
    };
    const auto observedValue = splitConcat ? anchorValue : entry.value;
    for (const auto& user : graph.valueUsers(observedValue))
        if (!dataUser(user.operation, user.operandIndex)) return {};
    const auto uses = graph.semanticBoundaryUses();
    for (const auto row : graph.semanticBoundaryUseIndicesForSource(node)) {
        const auto& use = uses[row];
        if (use.kind != "data" || (use.value != entry.value && (!splitConcat || use.value != anchorValue)) ||
            (use.user && !dataUser(use.user, use.operandIndex))) return {};
    }
    for (const auto row : graph.semanticBoundaryUseIndicesForNode(node)) {
        const auto& use = uses[row];
        if (use.kind != "data") return {};
    }
    entry.retainName = retainName;
    return node;
}

std::vector<uint8_t> reachableOperations(const Graph& graph)
{
    const auto operations = graph.operations();
    uint32_t lastIndex = 0;
    for (const auto operation : operations) lastIndex = std::max(lastIndex, operation.index);
    std::vector<uint8_t> reachable(static_cast<std::size_t>(lastIndex) + 1);
    std::vector<OperationId> pending;
    const auto add = [&](OperationId operation) {
        if (operation && !reachable[operation.index]) {
            reachable[operation.index] = 1;
            pending.push_back(operation);
        }
    };
    for (const auto& port : graph.outputPorts()) add(graph.valueDef(port.value));
    for (const auto& port : graph.inoutPorts()) {
        if (port.out) add(graph.valueDef(port.out));
        if (port.oe) add(graph.valueDef(port.oe));
    }
    // Keep dependencies of every state write and observable operation. This
    // calculation does not need DCE's bit and write coverage analysis.
    for (const auto operation : operations) {
        const auto effect = operationEffect(graph, operation);
        if (effect != OpEffect::Pure && effect != OpEffect::ReadState) add(operation);
    }
    while (!pending.empty()) {
        const auto operation = pending.back();
        pending.pop_back();
        for (const auto operand : graph.opOperands(operation)) add(graph.valueDef(operand));
    }
    return reachable;
}

bool reachableUse(std::span<const uint8_t> reachable, OperationId user)
{
    return reachable.empty() || !user || reachable[user.index];
}

bool hasMultipleNamedConsumers(const Graph& graph, SemanticId node, std::span<const uint8_t> reachable)
{
    const auto uses = graph.semanticBoundaryUses();
    SemanticId firstConsumer = 0;
    for (const auto row : graph.semanticBoundaryUseIndicesForSource(node)) {
        const auto& use = uses[row];
        const auto target = use.target;
        if (target == node || !reachableUse(reachable, use.user)) continue;
        if (firstConsumer && target != firstConsumer) return true;
        firstConsumer = target;
    }
    const auto anchor = *graph.semanticTree()->anchors(node).begin();
    return detail::hasRepeatedArrayLanes(graph, {anchor.index, anchor.generation, graph.id()}, reachable);
}

bool unusedAssignmentChain(const Graph& graph, OperationId operation)
{
    while (unnamedIdentityAssignment(graph, operation) && graph.opSemanticIds(operation).empty()) {
        const auto value = graph.opResults(operation).front();
        if (graph.valueIsInput(value) || graph.isDeclaredSymbol(graph.valueSymbol(value)) ||
            graph.isDeclaredSymbol(graph.operationSymbol(operation)) ||
            !graph.semanticBindingsForValue(value).empty() ||
            !graph.semanticBoundaryUseIndicesForValue(value).empty()) return false;
        const auto users = graph.valueUsers(value);
        if (users.empty()) return true;
        if (users.size() != 1) return false;
        operation = users.front().operation;
    }
    return false;
}

bool hasMultiplePhysicalConsumers(const Graph& graph, ValueId value, std::span<const uint8_t> reachable)
{
    const auto owners = graph.valueSemanticIds(value);
    if (owners.size() != 1) return true;
    const auto owner = owners.front();
    const auto uses = graph.semanticBoundaryUses();
    const auto rows = graph.semanticBoundaryUseIndicesForSource(owner);
    SemanticId consumer = 0;
    for (const auto row : rows) {
        const auto& use = uses[row];
        if (use.kind != "data" || use.value != value || use.target == owner ||
            !reachableUse(reachable, use.user)) continue;
        if (consumer && consumer != use.target) return true;
        consumer = use.target;
    }
    if (!consumer) return true;
    for (const auto& user : graph.valueUsers(value)) {
        if (!reachableUse(reachable, user.operation)) continue;
        const auto userOwners = graph.opSemanticIds(user.operation);
        if (userOwners.size() == 1 && userOwners.front() == consumer) continue;
        if (userOwners.empty() && std::ranges::any_of(rows, [&](std::size_t row) {
                const auto& use = uses[row];
                return use.kind == "data" && use.value == value && use.target == consumer &&
                       use.user == user.operation && use.operandIndex == user.operandIndex;
            })) continue;
        if (!unusedAssignmentChain(graph, user.operation)) return true;
    }
    return false;
}

std::vector<uint8_t> protectedPortNodes(const Graph& graph)
{
    std::vector<uint8_t> protectedNodes(graph.semanticTree()->nodeCapacity());
    const auto mark = [&](std::span<const int64_t> nodes) {
        for (const auto node : nodes)
            if (node > 0 && static_cast<uint64_t>(node) < protectedNodes.size())
                protectedNodes[static_cast<std::size_t>(node)] = 1;
    };
    for (const auto key : {"firrtl.semanticPortNodes", "firrtl.externalInstanceSemanticPortNodes"}) {
        const auto ports = graph.metadata(key);
        if (ports)
            if (const auto* nodes = std::get_if<std::vector<int64_t>>(&*ports)) mark(*nodes);
    }
    for (const auto op : graph.operations()) {
        if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::blackbox) continue;
        if (const auto nodes = readAttribute<std::vector<int64_t>>(graph, op, "semanticPortNodes"))
            mark(*nodes);
    }
    return protectedNodes;
}

std::vector<SemanticId> cyclicNamedDependencies(std::span<const SemanticId> nodes,
                                               std::span<const std::size_t> offsets,
                                               std::span<const SemanticId> successors,
                                               std::span<const SemanticId> remainingInputs)
{
    // Iterative Tarjan over the nodes left by the normal topological walk.
    constexpr auto finished = std::numeric_limits<SemanticId>::max();
    struct Frame {
        SemanticId node;
        std::size_t next;
        SemanticId low;
    };
    std::vector<SemanticId> entered(remainingInputs.size());
    std::vector<SemanticId> active, cyclic;
    std::vector<Frame> traversal;
    SemanticId nextIndex = 0;
    const auto enter = [&](SemanticId node) {
        entered[node] = ++nextIndex;
        active.push_back(node);
        traversal.push_back({node, offsets[node], entered[node]});
    };
    for (const auto root : nodes) {
        if (!remainingInputs[root] || entered[root]) continue;
        enter(root);
        while (!traversal.empty()) {
            auto& frame = traversal.back();
            if (frame.next != offsets[frame.node + 1]) {
                const auto successor = successors[frame.next++];
                if (!remainingInputs[successor]) continue;
                if (!entered[successor]) enter(successor);
                else frame.low = std::min(frame.low, entered[successor]);
                continue;
            }
            const auto [node, next, low] = frame;
            traversal.pop_back();
            if (low == entered[node]) {
                const bool cycle = active.back() != node;
                SemanticId member;
                do {
                    member = active.back();
                    active.pop_back();
                    entered[member] = finished;
                    if (cycle) cyclic.push_back(member);
                } while (member != node);
            }
            if (!traversal.empty()) traversal.back().low = std::min(traversal.back().low, low);
        }
    }
    return cyclic;
}

struct ResolvedNamedInputs {
    struct Range {
        SemanticId target;
        std::size_t begin;
        std::size_t end;
        bool ambiguous = false;
    };
    std::vector<Range> ranges;
    std::vector<SemanticId> sources;

    const Range* forNode(SemanticId target) const {
        const auto range = std::ranges::lower_bound(ranges, target, {}, &Range::target);
        if (range == ranges.end() || range->target != target) return nullptr;
        return &*range;
    }
};

std::vector<SemanticId> namedDependencyOrder(const Graph& graph,
                                             std::span<SemanticId> projectionSources = {},
                                             std::size_t originalNodeCapacity = std::numeric_limits<std::size_t>::max(),
                                             std::span<const uint8_t> needsResolvedInputs = {},
                                             ResolvedNamedInputs* resolvedInputs = nullptr)
{
    const auto& tree = *graph.semanticTree();
    const auto capacity = tree.nodeCapacity();
    std::vector<SemanticId> remainingInputs(capacity);
    std::vector<std::size_t> offsets(capacity + 1);
    std::vector<SemanticId> successors;
    {
        const auto snapshot = semanticConnections(graph);
        // Snapshot connections are ordered by target. A split projection
        // may resolve through its operand's owner without a stored use row.
        if (!projectionSources.empty()) {
            constexpr auto ambiguous = std::numeric_limits<SemanticId>::max();
            for (const auto& edge : snapshot.connections) {
                auto& source = projectionSources[edge.target];
                if (edge.kind != "dependency" || !edge.source ||
                    (source && source != *edge.source)) {
                    source = ambiguous;
                } else {
                    source = *edge.source;
                }
            }
        }
        if (resolvedInputs) {
            const auto& edges = snapshot.connections;
            for (std::size_t first = 0; first < edges.size();) {
                const auto target = edges[first].target;
                auto end = first + 1;
                while (end < edges.size() && edges[end].target == target) ++end;
                if (needsResolvedInputs[target]) {
                    const auto inputs = std::span(edges).subspan(first, end - first);
                    if (std::ranges::all_of(inputs, [&](const auto& edge) {
                            return edge.kind == "dependency" && edge.source && *edge.source != target;
                        })) {
                        const auto begin = resolvedInputs->sources.size();
                        for (const auto& edge : inputs) resolvedInputs->sources.push_back(*edge.source);
                        resolvedInputs->ranges.push_back({target, begin, resolvedInputs->sources.size()});
                    } else if (std::ranges::all_of(inputs, [&](const auto& edge) {
                            return edge.kind == "dependency" &&
                                (edge.source ? *edge.source != target :
                                    edge.reason == "ambiguous-native-boundary" &&
                                    !edge.candidates.empty() &&
                                    std::ranges::find(edge.candidates, target) == edge.candidates.end());
                        })) {
                        resolvedInputs->ranges.push_back({target, 0, 0, true});
                    }
                }
                first = end;
            }
        }
        const auto isSchedulingEdge = [](const SemanticConnection& edge) {
            return edge.source && *edge.source != edge.target &&
                   (edge.kind == "dependency" || edge.kind == "external_binding");
        };
        for (const auto& edge : snapshot.connections) {
            if (!isSchedulingEdge(edge)) continue;
            ++offsets[*edge.source + 1];
            ++remainingInputs[edge.target];
        }
        std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
        successors.resize(offsets.back());
        auto cursor = offsets;
        for (const auto& edge : snapshot.connections)
            if (isSchedulingEdge(edge)) successors[cursor[*edge.source]++] = edge.target;
    }

    std::vector<std::string> qualified;
    if (!tree.namesFlattened()) {
        qualified.resize(capacity);
        for (const auto node : tree.nodeIds()) qualified[node] = tree.qualifiedName(node);
    }
    const auto name = [&](SemanticId node) -> std::string_view {
        return qualified.empty() ? tree.name(node) : std::string_view(qualified[node]);
    };
    // Compare the flattened path with the FIRRTL graph's separator so the
    // worklist is stable across construction and storage orders.
    const auto scheduleByte = [](unsigned char byte) -> unsigned char {
        return byte == '.' ? '$' : byte;
    };
    const auto nameLess = [&](SemanticId left, SemanticId right) {
        // Array members are appended to the FIRRTL worklist in creation order.
        const bool leftCreated = left >= originalNodeCapacity;
        const bool rightCreated = right >= originalNodeCapacity;
        if (leftCreated != rightCreated) return !leftCreated;
        if (leftCreated) return left < right;
        const auto leftName = name(left), rightName = name(right);
        const auto comparison = std::lexicographical_compare_three_way(
            leftName.begin(), leftName.end(), rightName.begin(), rightName.end(),
            [&](char a, char b) { return scheduleByte(a) <=> scheduleByte(b); });
        return comparison < 0 || (comparison == 0 && left < right);
    };

    const auto nodes = tree.nodeIds();
    std::vector<SemanticId> stack;
    for (const auto node : nodes)
        if (!remainingInputs[node]) stack.push_back(node);
    std::ranges::sort(stack, nameLess);
    std::vector<SemanticId> order;
    order.reserve(tree.size());
    const auto releaseSuccessors = [&](SemanticId node) {
        for (auto index = offsets[node]; index < offsets[node + 1]; ++index) {
            const auto successor = successors[index];
            auto& inputs = remainingInputs[successor];
            if (inputs && --inputs == 0) stack.push_back(successor);
        }
    };
    const auto drain = [&] {
        while (!stack.empty()) {
            const auto node = stack.back();
            stack.pop_back();
            order.push_back(node);
            const auto readyBegin = stack.size();
            releaseSuccessors(node);
            if (stack.size() > readyBegin + 1)
                std::ranges::sort(std::span(stack).subspan(readyBegin), nameLess);
        }
    };
    drain();
    if (order.size() != nodes.size()) {
        // A packed semantic node can group several dependent lanes into a
        // cycle. Keep cyclic names opaque but release their acyclic users.
        const auto cyclic = cyclicNamedDependencies(nodes, offsets, successors, remainingInputs);
        for (const auto node : cyclic) remainingInputs[node] = 0;
        for (const auto node : cyclic) releaseSuccessors(node);
        std::ranges::sort(stack, nameLess);
        drain();
    }
    return order;
}

std::size_t shareCommonExpressions(Graph& graph, bool retireNamedNodes)
{
    const auto reachable = retireNamedNodes ? reachableOperations(graph) : std::vector<uint8_t>{};
    std::unordered_map<ExpressionId, std::vector<Entry>> groups;
    groups.reserve(graph.operations().size());
    std::unordered_map<SemanticId, ExpressionId> projectionKeys;
    ExpressionInterner interner(graph, retireNamedNodes);
    for (const auto op : graph.operations()) {
        if (!pureCandidate(graph, op)) continue;
        // The pass looks through these wiring operations when comparing their
        // users. Adding them to the same group as their sources could reverse
        // a producer/consumer edge when choosing a physical representative.
        if (retireNamedNodes && unnamedIdentityAssignment(graph, op)) continue;
        const auto result = graph.opResults(op)[0];
        const auto users = graph.valueUsers(result);
        const auto first = std::ranges::find_if(users, [&](const auto& user) {
            return reachableUse(reachable, user.operation);
        });
        const bool multipleConsumers = first != users.end() && std::any_of(first + 1, users.end(),
            [&](const auto& user) {
                return user.operation != first->operation && reachableUse(reachable, user.operation);
            });
        const bool projectionWrapper = retireNamedNodes && wrapsStaticProjection(graph, op);
        if (retireNamedNodes && (projectionWrapper || graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::sliceStatic)) {
            const auto nodes = graph.valueSemanticIds(result);
            if (nodes.size() == 1 && graph.semanticTree()->anchors(nodes.front()).size() == 1)
                projectionKeys.emplace(nodes.front(), interner.valueKey(result));
        }
        const auto expression = interner.rootKey(op, result, projectionWrapper);
        groups[expression].push_back({op, result, multipleConsumers});
    }

    struct NamedMerge {
        SemanticId node;
        SemanticId representative;
        Entry from;
        Entry to;
        bool moveAssignmentOwners = false;
    };
    struct NamedGroup {
        std::vector<std::pair<SemanticId, std::size_t>> members;
        bool multipleConsumers = false;
        bool resolvedArrayInputs = false;
    };
    struct PredecessorKey {
        enum class Kind { Node, Expression, ArrayBoundary, ResolvedInput, ExactCopyInput };
        Kind kind;
        uint64_t id;
        auto operator<=>(const PredecessorKey&) const = default;
    };
    using NamedGroups = std::map<std::vector<PredecessorKey>, NamedGroup>;
    using NamedExpression = std::pair<std::vector<Entry>*, NamedGroups>;
    struct NamedCandidate {
        NamedExpression* expression = nullptr;
        std::size_t entry = 0;
        bool multipleConsumers = false;
        bool splitConcat = false;
    };

    const auto* tree = graph.semanticTree();
    const auto protectedNodes = retireNamedNodes ? protectedPortNodes(graph) : std::vector<uint8_t>{};
    std::vector<NamedMerge> namedMerges;
    std::vector<SemanticId> retired;
    std::vector<SemanticId> replacements(protectedNodes.size());
    std::size_t shared = 0;
    auto* observer = graph.semanticExchangeObserver();
    if (retireNamedNodes) {
        const auto projectionSourcesSize = projectionKeys.empty() ? 0 : tree->nodeCapacity();
        std::vector<SemanticId> projectionSources(projectionSourcesSize);
        std::span<const int64_t> sourceRanks;
        for (const auto& attribute : graph.metadata()) {
            if (attribute.key == detail::kCommonExprSourceOrder) {
                if (const auto* ranks = std::get_if<std::vector<int64_t>>(&attribute.value)) sourceRanks = *ranks;
                break;
            }
        }
        std::vector<NamedCandidate> candidates(tree->nodeCapacity());
        std::vector<uint8_t> needsResolvedInputs(tree->nodeCapacity());
        std::vector<NamedExpression> expressions;
        expressions.reserve(std::ranges::count_if(groups, [](const auto& group) {
            return group.second.size() > 1;
        }));
        for (auto& [key, entries] : groups) {
            (void)key;
            if (entries.size() < 2) continue;
            auto& expression = expressions.emplace_back(&entries, NamedGroups{});
            for (std::size_t index = 0; index < entries.size(); ++index) {
                const auto node = ordinaryNamedResult(graph, entries[index], protectedNodes);
                if (node) {
                    const auto anchor = *tree->anchors(node).begin();
                    const ValueId value{anchor.index, anchor.generation, graph.id()};
                    const auto operation = graph.valueDef(value);
                    const bool splitConcat = operation && graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::concat &&
                        readAttribute<bool>(graph, operation, detail::kSplitConcatAnchor).value_or(false);
                    candidates[node] = {&expression, index, entries[index].multipleConsumers, splitConcat};
                    needsResolvedInputs[node] = operation == entries[index].op &&
                        identityAssignment(graph, operation) &&
                        graph.semanticBoundaryUseIndicesForNode(node).empty() &&
                        node < sourceRanks.size() && sourceRanks[node] > 0;
                }
            }
        }
        ResolvedNamedInputs resolvedInputs;
        const auto order = namedDependencyOrder(graph, projectionSources, std::numeric_limits<std::size_t>::max(),
                                                needsResolvedInputs, &resolvedInputs);

        const auto uses = graph.semanticBoundaryUses();
        using PredecessorRepresentatives = std::map<PredecessorKey, SemanticId>;
        std::unordered_map<ExpressionId, PredecessorRepresentatives> projections;
        std::vector<SemanticId> canonical(tree->nodeCapacity());
        std::vector<std::vector<SemanticId>> arrayBoundaries(tree->nodeCapacity());
        std::vector<PredecessorKey> precedingInputs;
        for (const auto node : order) {
            const auto& candidate = candidates[node];
            const auto cohorts = candidate.expression ? &candidate.expression->second : nullptr;
            const auto index = candidate.entry;
            const auto projection = projectionKeys.find(node);
            const bool compareInputs = cohorts || projection != projectionKeys.end();
            precedingInputs.clear();
            bool resolvedArrayInputs = false;
            auto& boundaries = arrayBoundaries[node];
            for (const auto row : graph.semanticBoundaryUseIndicesForNode(node)) {
                const auto& use = uses[row];
                if (use.source == node) continue;
                if (use.kind == "data" && use.value) {
                    // Named references to an array stop at the current array
                    // Node. Through scalar aliases propagate its identity.
                    if (!graph.valueShape(use.value).empty()) {
                        boundaries.push_back(use.source);
                    } else {
                        const auto& inherited = arrayBoundaries[use.source];
                        boundaries.insert(boundaries.end(), inherited.begin(), inherited.end());
                    }
                    if (compareInputs)
                        precedingInputs.push_back({PredecessorKey::Kind::Expression, interner.valueKey(use.value)});
                } else if (compareInputs) {
                    precedingInputs.push_back({PredecessorKey::Kind::Node,
                                               canonical[use.source] ? canonical[use.source] : use.source});
                }
            }
            std::ranges::sort(boundaries);
            boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());
            if (!compareInputs) continue;
            for (const auto boundary : boundaries)
                precedingInputs.push_back({PredecessorKey::Kind::ArrayBoundary, boundary});
            if (cohorts && needsResolvedInputs[node]) {
                // Ownership resolves scalar inputs even when lowering left no
                // explicit boundary. Keep their exact named identities.
                const auto* resolved = resolvedInputs.forNode(node);
                if (resolved && resolved->ambiguous) {
                    // Array reconstruction can give the same physical bit
                    // several semantic owners. Compare the copied SSA value.
                    const auto operation = (*candidate.expression->first)[index].op;
                    auto input = graph.opOperands(operation).front();
                    for (auto remaining = graph.operations().size(); remaining; --remaining) {
                        const auto producer = graph.valueDef(input);
                        if (!producer || !unnamedIdentityAssignment(graph, producer) ||
                            !graph.semanticBindingsForValue(input).empty()) break;
                        input = graph.opOperands(producer).front();
                    }
                    if (graph.valueShape(input).empty())
                        precedingInputs.push_back({PredecessorKey::Kind::ExactCopyInput,
                                                   (uint64_t{input.index} << 32) | input.generation});
                } else if (resolved) {
                    const auto inputs = std::span(resolvedInputs.sources).subspan(
                        resolved->begin, resolved->end - resolved->begin);
                    if (std::ranges::all_of(inputs, [&](const auto source) {
                            return std::ranges::none_of(tree->anchors(source), [&](const auto anchor) {
                                return !graph.valueShape({anchor.index, anchor.generation, graph.id()}).empty();
                            });
                        })) {
                        for (const auto source : inputs) {
                            precedingInputs.push_back({PredecessorKey::Kind::ResolvedInput, source});
                            resolvedArrayInputs = resolvedArrayInputs || !arrayBoundaries[source].empty();
                        }
                    }
                }
            }
            std::ranges::sort(precedingInputs);
            precedingInputs.erase(std::unique(precedingInputs.begin(), precedingInputs.end()), precedingInputs.end());
            if (projection != projectionKeys.end()) {
                // Split children can retain projected bindings while still
                // witnessing equivalence for downstream named expressions.
                const auto source = projectionSources[node];
                if (source && source != node && source != std::numeric_limits<SemanticId>::max()) {
                    auto& bySource = projections[projection->second];
                    canonical[node] = bySource.try_emplace(PredecessorKey{
                                                              PredecessorKey::Kind::Node,
                                                              canonical[source] ? canonical[source] : source},
                                                          node).first->second;
                }
            }
            if (!cohorts || precedingInputs.empty()) continue;
            auto& named = (*cohorts)[precedingInputs];
            // Downstream candidates may compare equal through these Nodes
            // even when this group is too small to retire any of its names.
            if (!canonical[node])
                canonical[node] = named.members.empty() ? node : named.members.front().first;
            named.members.emplace_back(node, index);
            named.resolvedArrayInputs = named.resolvedArrayInputs || resolvedArrayInputs;
            named.multipleConsumers = named.multipleConsumers ||
                (candidates[node].splitConcat && candidates[node].multipleConsumers) ||
                hasMultipleNamedConsumers(graph, node, reachable);
        }

        for (const auto& [expression, byPredecessors] : expressions) {
            auto& entries = *expression;
            const auto width = graph.valueWidth(entries.front().value);
            std::size_t physicalRepresentative = 0;
            for (const auto& [inputs, named] : byPredecessors) {
                if (named.members.size() < 2) continue;
                if (named.members.size() < kMinimumCommonExpressions && width <= kBasicWidth && !named.multipleConsumers) {
                    // The copy exception is for forwarding. A local computation
                    // still uses the regular threshold when an assign names its result.
                    if (named.resolvedArrayInputs || !std::ranges::all_of(named.members, [&](const auto& member) {
                            const auto copy = entries[member.second].op;
                            return graph.opKind(copy) == ::wolvrix::lib::dialect::grh::op::assign &&
                                   !implementsNamedComputation(graph, copy, member.first);
                        })) continue;
                }
                // Later rewrites can collapse distinct paths and change traversal order.
                // Only use the source order when it ranks the entire group.
                const bool ranked = std::ranges::all_of(named.members, [&](const auto& member) {
                    return member.first < sourceRanks.size() && sourceRanks[member.first] > 0;
                });
                const auto chosen = std::ranges::min_element(named.members, [&](const auto& left, const auto& right) {
                    const bool leftRetained = entries[left.second].mustRetainName(ranked);
                    const bool rightRetained = entries[right.second].mustRetainName(ranked);
                    if (leftRetained != rightRetained) return leftRetained;
                    if (ranked) return sourceRanks[left.first] < sourceRanks[right.first];
                    return !entries[left.second].sharedAssignment && entries[right.second].sharedAssignment;
                });
                const auto [representativeNode, representative] = *chosen;
                for (const auto& [node, index] : named.members) {
                    if (node == representativeNode) continue;
                    auto& duplicate = entries[index];
                    const bool moveAssignmentOwners = duplicate.sharedAssignment && ranked &&
                        !entries[representative].sharedAssignment &&
                        inputs.size() == 1 && inputs.front().kind == PredecessorKey::Kind::ExactCopyInput;
                    if ((duplicate.sharedAssignment && !moveAssignmentOwners) || duplicate.mustRetainName(ranked)) continue;
                    duplicate.retiredName = true;
                    namedMerges.push_back({node, representativeNode, duplicate, entries[representative],
                                           moveAssignmentOwners});
                    retired.push_back(node);
                    replacements[node] = representativeNode;
                    if (index == 0) physicalRepresentative = representative;
                }
            }
            if (physicalRepresentative) std::swap(entries.front(), entries[physicalRepresentative]);
        }
    }

    for (const auto& merge : namedMerges) {
        if (observer) observer->nodeMerged(merge.node, merge.representative);
        if (merge.moveAssignmentOwners) {
            const auto owners = graph.opSemanticIds(merge.from.op);
            std::vector<SemanticId> consumers;
            for (const auto owner : owners)
                if (owner != merge.node && !replacements[owner]) consumers.push_back(owner);
            graph.updateOpSemanticIds(merge.from.op, consumers, {});
            graph.addOpSemanticIds(merge.to.op, consumers);
        }
        // The consumer now uses the representative expression. Move its
        // membership from the replaced producer to that expression as well.
        if (const auto consumer = merge.from.muxConsumer; consumer && !replacements[consumer]) {
            graph.updateOpSemanticIds(merge.from.op, std::span(&consumer, 1), {});
            graph.addOpSemanticIds(merge.to.op, std::span(&consumer, 1));
        }
        // Preserve outgoing source edges. Edges into a retired computation
        // disappear with its implementation; the representative has its own.
        const auto rows = graph.semanticBoundaryUseIndicesForSource(merge.node);
        for (const auto row : rows) {
            auto use = graph.semanticBoundaryUses()[row];
            if (replacements[use.target] || use.target == merge.representative) continue;
            use.source = merge.representative;
            graph.addSemanticBoundaryUse(std::move(use));
        }
    }
    if (!retired.empty()) graph.replaceSemanticNodes(retired, {});
    for (const auto& merge : namedMerges) {
        if (observer) {
            for (const auto& user : graph.valueUsers(merge.from.value))
                observer->operandRewritten(user.operation, user.operandIndex, merge.from.value,
                                           user.operandIndex, merge.to.value, "common_expression");
        }
        if (ingest::node::annotated(graph, merge.from.op)) {
            auto target = ingest::node::read(graph, merge.to.op);
            const auto source = ingest::node::read(graph, merge.from.op);
            target.origins.insert(target.origins.end(), source.origins.begin(), source.origins.end());
            ingest::node::write(graph, merge.to.op, std::move(target));
        }
        if (const auto origins = core::detail::getOriginModules(graph, merge.from.op))
            core::detail::mergeOriginModules(graph, merge.to.op, *origins);
        graph.replaceAllUses(merge.from.value, merge.to.value);
        ++shared;
    }
    // Inspect ownership after retiring the named duplicates.
    const auto hasPhysicalSharingFanout = [&](const Entry& entry) {
        // Several SSA users can implement a single downstream FIRRTL Node.
        return entry.multipleConsumers &&
               (!retireNamedNodes || hasMultiplePhysicalConsumers(graph, entry.value, reachable));
    };
    std::vector<SemanticId> representativeNodes;
    const auto sharePhysicalGroup = [&](const auto& entries, const auto& entryAt) {
        if (entries.size() < 2) return;
        const auto& representative = entryAt(entries.front());
        const bool merge = entries.size() >= kMinimumCommonExpressions ||
                           graph.valueWidth(representative.value) > kBasicWidth ||
                           std::ranges::any_of(entries, hasPhysicalSharingFanout, entryAt);
        if (!merge) return;
        if (observer) {
            const auto ids = graph.valueSemanticIds(representative.value);
            representativeNodes.assign(ids.begin(), ids.end());
        }
        for (const auto& item : std::span(entries).subspan(1)) {
            const auto& duplicate = entryAt(item);
            if (duplicate.retiredName || duplicate.sharedAssignment) continue;
            if (observer) {
                for (const auto from : graph.valueSemanticIds(duplicate.value))
                    for (const auto to : representativeNodes)
                        observer->nodeMerged(from, to);
                for (const auto& user : graph.valueUsers(duplicate.value))
                    observer->operandRewritten(user.operation, user.operandIndex, duplicate.value,
                                               user.operandIndex, representative.value, "common_expression");
            }
            if (ingest::node::annotated(graph, representative.op) || ingest::node::annotated(graph, duplicate.op))
                ingest::node::mergeCseOperations(graph, representative.op, duplicate.op);
            else
                graph.mergeOpSemanticIds(representative.op, duplicate.op);
            if (const auto origins = core::detail::getOriginModules(graph, duplicate.op))
                core::detail::mergeOriginModules(graph, representative.op, *origins);
            graph.replaceAllUses(duplicate.value, representative.value);
            // Retain duplicate operation and value rows until explicit DCE.
            ++shared;
        }
    };

    std::unordered_map<SemanticId, std::size_t> groupForOwner;
    std::vector<std::vector<const Entry*>> ownerGroups;
    for (const auto& [key, entries] : groups) {
        (void)key;
        if (entries.size() < 2) continue;
        if (!retireNamedNodes) {
            sharePhysicalGroup(entries, std::identity{});
            continue;
        }
        groupForOwner.clear();
        std::size_t groupCount = 0;
        for (const auto& entry : entries) {
            if (entry.retiredName) continue;
            const auto owner = physicalSharingOwner(graph, entry);
            if (!owner) continue;
            const auto [group, inserted] = groupForOwner.try_emplace(*owner, groupCount);
            if (inserted) {
                if (groupCount == ownerGroups.size()) ownerGroups.emplace_back();
                ownerGroups[groupCount++].clear();
            }
            ownerGroups[group->second].push_back(&entry);
        }
        for (std::size_t group = 0; group < groupCount; ++group)
            sharePhysicalGroup(ownerGroups[group], [](const Entry* entry) -> const Entry& { return *entry; });
    }
    return shared;
}

} // namespace

void detail::recordCommonExprSourceOrder(Graph& graph, std::size_t originalNodeCapacity)
{
    const auto order = namedDependencyOrder(graph, {}, originalNodeCapacity);
    std::vector<int64_t> ranks(graph.semanticTree()->nodeCapacity());
    for (std::size_t index = 0; index < order.size(); ++index)
        ranks[order[index]] = static_cast<int64_t>(index + 1);
    graph.setMetadata(detail::kCommonExprSourceOrder, std::move(ranks));
}

CommonExprPass::CommonExprPass(CommonExprOptions options)
    : core::Pass("common-expr", "common-expr", "GSIM-compatible common expression sharing on ordinary GRH", nullptr, false),
      options_(std::move(options))
{}


core::PassResult CommonExprPass::run()
{
    core::PassResult result;
    try {
        Graph& graph = [&]() -> Graph& {
            if (options_.top.empty()) {
                if (design().topGraphs().size() != 1)
                    throw std::invalid_argument("Select exactly one top graph with -top");
                return *design().findGraph(design().topGraphs()[0]);
            }
            auto* selected = design().findGraph(options_.top);
            if (!selected) throw std::invalid_argument("Top graph does not exist: " + options_.top);
            return *selected;
        }();
        detail::verifyBaseOperations(graph, id());
        SemanticNodeEvolution evolution(graph, {}, id(), {}, true);
        evolution.begin("share-common-expressions");
        const bool retireNamedNodes = !keepDeclaredSymbols() && graph.semanticTree() &&
                                      graph.metadata("firrtl.nodeAnnotations") == AttributeValue(true);
        const auto shared = shareCommonExpressions(graph, retireNamedNodes);
        result.changed = shared != 0;
        detail::verifyBaseOperations(graph, id());
        evolution.finish();
        const auto summary = "shared=" + std::to_string(shared) +
            " operations=" + std::to_string(graph.operations().size());
        info(summary);
        logInfo(summary);
    } catch (const std::exception& error) {
        this->error(error.what());
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform
