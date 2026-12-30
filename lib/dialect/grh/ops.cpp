#include "dialect/grh/ops.hpp"

#include "core/attributes.hpp"
#include "core/detail/attribute_keys.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace wolvrix::lib::dialect::grh {

using namespace core;

namespace {

std::string checkBase(const LogicalType& type) {
    if (type.kind != ValueType::Logic || type.shape.empty())
        return "base must be a shaped Logic value";
    try { type.validate(); }
    catch (const std::exception& error) { return error.what(); }
    return {};
}

std::string checkEntry(const Graph& graph, const LogicalType& base, const CombArrayUpdateEntry& entry) {
    if (entry.indices.size() > base.shape.size()) return "index count exceeds array rank";
    const auto enable = graph.valueLogicalType(entry.enable);
    if (enable.kind != ValueType::Logic || enable.width != 1 || enable.isSigned || !enable.shape.empty())
        return "enable must be an unsigned one-bit scalar Logic value";
    if (base.domain == LogicDomain::TwoState && enable.domain != LogicDomain::TwoState)
        return "TwoState updates require TwoState enable";
    LogicalType expected = base;
    for (std::size_t axis = 0; axis < entry.indices.size(); ++axis) {
        const auto index = graph.valueLogicalType(entry.indices[axis]);
        if (index.kind != ValueType::Logic || index.width <= 0 || index.isSigned || !index.shape.empty())
            return "indices must be positive-width unsigned scalar Logic values";
        if (base.domain == LogicDomain::TwoState && index.domain != LogicDomain::TwoState)
            return "TwoState updates require TwoState indices";
        expected.width /= base.shape[axis];
    }
    expected.shape.erase(expected.shape.begin(), expected.shape.begin() + entry.indices.size());
    if (graph.valueLogicalType(entry.data) != expected)
        return "data must match the addressed suffix array's full LogicalType";
    return {};
}

} // namespace

CombArrayUpdateView::CombArrayUpdateView(const Graph& graph, OperationId operation) {
    if (graph.opKind(operation) != op::combArrayUpdate)
        throw std::invalid_argument("CombArrayUpdateView requires grh.combArrayUpdate");
    operands_ = graph.opOperands(operation);
    const auto attribute = graph.opAttrRange(operation).find("indexCounts");
    if (!attribute || attribute->value().kind() != AttrValueKind::IntList)
        throw std::invalid_argument("grh.combArrayUpdate requires indexCounts:int[]");
    counts_ = attribute->value().asIntList();
    if (counts_.empty() || operands_.empty())
        throw std::invalid_argument("grh.combArrayUpdate requires a base and at least one update");
    std::size_t offset = 1;
    for (const int64_t count : counts_) {
        if (count < 0 || static_cast<uint64_t>(count) > std::numeric_limits<std::size_t>::max() - 2)
            throw std::invalid_argument("grh.combArrayUpdate index count is negative or overflows");
        const auto groupSize = static_cast<std::size_t>(count) + 2;
        if (offset > operands_.size() || groupSize > operands_.size() - offset)
            throw std::invalid_argument("grh.combArrayUpdate operand groups exceed the operand list");
        offset += groupSize;
    }
    if (offset != operands_.size())
        throw std::invalid_argument("grh.combArrayUpdate has operands outside its declared groups");
}

CombArrayUpdateEntry CombArrayUpdateView::Iterator::operator*() const {
    const auto count = static_cast<std::size_t>(view_->counts_[group_]);
    return {view_->operands_[offset_], view_->operands_.subspan(offset_ + 1, count),
            view_->operands_[offset_ + count + 1]};
}

CombArrayUpdateView::Iterator& CombArrayUpdateView::Iterator::operator++() {
    offset_ += static_cast<std::size_t>(view_->counts_[group_]) + 2;
    ++group_;
    return *this;
}

slang::SVInt evaluateCombArrayUpdate(const Graph& graph, OperationId operation,
                               std::span<const slang::SVInt> values) {
    if (auto problem = verifyCombArrayUpdate(graph, operation); !problem.empty())
        throw std::invalid_argument("grh.combArrayUpdate: " + problem);
    const auto operands = graph.opOperands(operation);
    if (values.size() != operands.size())
        throw std::invalid_argument("grh.combArrayUpdate evaluation operand count mismatch");
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (values[i].getBitWidth() != static_cast<uint32_t>(graph.valueWidth(operands[i])))
            throw std::invalid_argument("grh.combArrayUpdate evaluation operand width mismatch");
        if (graph.valueDomain(operands[i]) == LogicDomain::TwoState && values[i].hasUnknown())
            throw std::invalid_argument("grh.combArrayUpdate TwoState operand contains X/Z");
    }
    const CombArrayUpdateView view(graph, operation);
    const auto type = graph.valueLogicalType(view.base());
    const auto leafWidth = type.leafWidth();
    const int64_t leaves = type.width / leafWidth;
    auto result = values.front();
    std::vector<int64_t> coordinates(type.shape.size());
    std::vector<slang::SVInt> updatedLeaves;
    updatedLeaves.reserve(static_cast<std::size_t>(leaves));
    std::size_t operand = 1;
    for (const auto entry : view) {
        updatedLeaves.clear();
        const auto& data = values[operand + entry.indices.size() + 1];
        int64_t suffixLeaves = leaves;
        for (std::size_t axis = 0; axis < entry.indices.size(); ++axis)
            suffixLeaves /= type.shape[axis];
        for (int64_t leaf = 0; leaf < leaves; ++leaf) {
            auto remainder = leaf;
            for (std::size_t axis = type.shape.size(); axis-- > 0;) {
                coordinates[axis] = remainder % type.shape[axis];
                remainder /= type.shape[axis];
            }
            auto match = static_cast<slang::logic_t>(values[operand]);
            for (std::size_t axis = 0; axis < entry.indices.size(); ++axis) {
                auto index = values[operand + axis + 1];
                index.setSigned(false);
                const auto coordinateWidth = std::max<uint32_t>(1, std::bit_width(static_cast<uint64_t>(coordinates[axis])));
                const auto width = std::max(index.getBitWidth(), coordinateWidth);
                match = match & (index.zext(width) == slang::SVInt(width, static_cast<uint64_t>(coordinates[axis]), false));
            }
            const int32_t begin = static_cast<int32_t>(leaf * leafWidth);
            const int32_t dataBegin = static_cast<int32_t>((leaf % suffixLeaves) * leafWidth);
            const auto prior = result.slice(begin + leafWidth - 1, begin);
            const auto payload = data.slice(dataBegin + leafWidth - 1, dataBegin);
            // Rebuild instead of SVInt::set: its known-to-unknown promotion
            // does not preserve all prior known words in the vendored version.
            updatedLeaves.push_back(slang::SVInt::conditional(slang::SVInt(match), payload, prior));
        }
        std::reverse(updatedLeaves.begin(), updatedLeaves.end());
        result = slang::SVInt::concat(updatedLeaves);
        operand += entry.indices.size() + 2;
    }
    result.setSigned(type.isSigned);
    return result;
}

ValueId createCombArrayUpdate(Graph& graph, ValueId base, std::span<const CombArrayUpdateEntry> updates) {
    const auto type = graph.valueLogicalType(base);
    if (auto problem = checkBase(type); !problem.empty())
        throw std::invalid_argument("grh.combArrayUpdate: " + problem);
    if (updates.empty()) throw std::invalid_argument("grh.combArrayUpdate requires at least one update");
    std::size_t operandCount = 1;
    for (const auto& entry : updates) {
        if (auto problem = checkEntry(graph, type, entry); !problem.empty())
            throw std::invalid_argument("grh.combArrayUpdate: " + problem);
        if (entry.indices.size() > std::numeric_limits<std::size_t>::max() - 2 ||
            operandCount > std::numeric_limits<std::size_t>::max() - entry.indices.size() - 2)
            throw std::overflow_error("grh.combArrayUpdate operand count overflows");
        operandCount += entry.indices.size() + 2;
    }
    // Copy borrowed references before allocating values, operations or attrs.
    std::vector<ValueId> operands;
    std::vector<int64_t> counts;
    operands.reserve(operandCount);
    counts.reserve(updates.size());
    operands.push_back(base);
    for (const auto& entry : updates) {
        counts.push_back(static_cast<int64_t>(entry.indices.size()));
        operands.push_back(entry.enable);
        operands.insert(operands.end(), entry.indices.begin(), entry.indices.end());
        operands.push_back(entry.data);
    }
    const auto result = graph.createValue(type);
    const auto operation = graph.createTemporaryOperation(op::combArrayUpdate);
    for (const auto operand : operands) graph.addOperand(operation, operand);
    graph.addResult(operation, result);
    graph.setAttr(operation, "indexCounts", std::move(counts));
    return result;
}

} // namespace wolvrix::lib::dialect::grh

namespace wolvrix::lib::dialect::grh::op {
namespace {

using Warning = OpDefination::Warning;

constexpr std::size_t any = OpDefination::unbounded;

bool hasAttr(const Graph& graph, OperationId op, std::string_view name)
{
    return graph.opAttrRange(op).find(name).has_value();
}

std::string shapeText(std::span<const int64_t> shape)
{
    std::string result = "[";
    for (const auto dim : shape) {
        if (result.size() > 1) result += ',';
        result += std::to_string(dim);
    }
    return result + ']';
}

bool shapesEqual(std::span<const int64_t> lhs, std::span<const int64_t> rhs)
{
    return std::ranges::equal(lhs, rhs);
}

bool matchesStateKind(const Graph& graph, OperationId declaration,
                      const LogicalType& state, const LogicalType& value)
{
    return (!hasAttr(graph, declaration, "valueType") || value.kind == state.kind) &&
           (!hasAttr(graph, declaration, "domain") || value.domain == state.domain);
}

std::string verifyStateInit(const Graph& graph, OperationId op)
{
    for (const auto attribute : graph.opAttrRange(op)) {
        if (!attribute.key().starts_with("initSpec")) continue;
        if (!hasAttr(graph, op, "initSpecKinds")) return "Incomplete typed InitSpec attributes";
        stateInitSpec(graph, op);
        break;
    }
    return {};
}

std::string verifyRegisterCurrentBinding(const Graph& graph, const SemanticBinding& binding)
{
    if (binding.role != SemanticBindingRole::RegisterCurrent) return {};
    const auto results = graph.opResults(binding.operation);
    if (std::ranges::find(results, binding.value) == results.end())
        return "register-current semantic binding differs from its reader result";
    return {};
}

std::string verifyRegisterNextBinding(const Graph& graph, const SemanticBinding& binding,
                                      std::size_t dataSlot)
{
    if (binding.role != SemanticBindingRole::RegisterNext) return {};
    const auto operands = graph.opOperands(binding.operation);
    if (dataSlot >= operands.size() || operands[dataSlot] != binding.value)
        return "register-next semantic binding differs from the writer data operand";
    return {};
}

std::string verifyIndexedRegisterNextBinding(const Graph& graph, const SemanticBinding& binding,
                                             std::size_t dataAndMaskSlots)
{
    if (binding.role != SemanticBindingRole::RegisterNext) return {};
    const auto eventStart = firstEventOperandIndex(graph, binding.operation);
    if (!eventStart || *eventStart <= dataAndMaskSlots)
        return "register-next semantic binding writer data layout is invalid";
    return verifyRegisterNextBinding(graph, binding, *eventStart - dataAndMaskSlots);
}

OperationId verifyStateTarget(const Graph& graph, OperationId op, OperationKind targetKind,
                              std::string_view targetKey)
{
    const auto name = readAttribute<std::string>(graph, op, targetKey);
    if (!name || name->empty())
        throw std::invalid_argument("requires non-empty " + std::string(targetKey));
    const auto target = graph.findOperation(*name);
    if (!target || graph.opKind(target) != targetKind)
        throw std::invalid_argument(std::string(targetKey) + " does not name a " +
                                    std::string(toString(targetKind)) + ": " + *name);
    return target;
}

enum class RegisterWriteAccess { Whole, Indexed, Fill };

std::string verifyExemptEvent(const Graph& graph, OperationId op)
{
    const auto exempt = readAttribute<bool>(graph, op, "firrtl.eventExempt");
    if (!exempt) return {};
    if (!*exempt || graph.metadata("grhsim.model") != std::optional<AttributeValue>(std::string("single-clock")))
        return "event exemption requires a single-clock graph";
    const auto edges = readAttribute<std::vector<std::string>>(graph, op, "eventEdge");
    const auto args = graph.opOperands(op);
    if (args.empty() || !edges || *edges != std::vector<std::string>{"posedge"})
        return "malformed exempt event tail";
    const auto pulse = args.back();
    const auto def = graph.valueDef(pulse);
    if (!def || graph.opKind(def) != constant || graph.valueWidth(pulse) != 1 ||
        graph.valueType(pulse) != ValueType::Logic || !graph.valueShape(pulse).empty())
        return "exempt event must be constant one";
    const auto literal = readAttribute<std::string>(graph, def, "constValue");
    if (!literal) return "exempt event missing constant value";
    const auto value = slang::SVInt::fromString(*literal).resize(1);
    return !value.hasUnknown() && value.getRawPtr()[0] == 1 ? "" : "exempt event must be constant one";
}

std::string verifyRegisterWrite(const Graph& graph, OperationId op, const Warning& warning,
                                RegisterWriteAccess access, bool masked)
{
    if (const auto problem = verifyExemptEvent(graph, op); !problem.empty()) return problem;
    const auto target = verifyStateTarget(graph, op, registerDecl, "regSymbol");
    const auto state = stateLogicalType(graph, target);
    if (readAttribute<int64_t>(graph, op, "writerOrder").value() < 0) return "writerOrder must be nonnegative";

    const auto operands = graph.opOperands(op);
    if (graph.valueWidth(operands.front()) != 1) return "updateCond must be 1 bit";
    const auto edges = readAttribute<std::vector<std::string>>(graph, op, "eventEdge").value();
    const auto eventStart = firstEventOperandIndex(graph, op);
    if (!eventStart || edges.empty() || *eventStart + edges.size() != operands.size())
        return "operand count does not match the eventEdge layout";

    int64_t expectedWidth = state.width;
    if (access == RegisterWriteAccess::Indexed) {
        const auto indexCount = arrayPortIndexCount(graph, op);
        if (!indexCount || *indexCount > state.shape.size())
            return "index count out of range for register rank " + std::to_string(state.shape.size());
        for (std::size_t axis = 0; axis < *indexCount; ++axis) expectedWidth /= state.shape[axis];
        if (warning && std::ranges::any_of(operands.subspan(1, *indexCount),
                [&](ValueId index) { return !graph.valueShape(index).empty(); }))
            warning(std::string(toString(graph.opKind(op))) + " index operand carries a shape (read as flat integer)");
    } else if (access == RegisterWriteAccess::Fill) {
        expectedWidth = state.leafWidth();
    }

    const std::size_t dataIndex = *eventStart - (masked ? 2 : 1);
    if (graph.valueWidth(operands[dataIndex]) != expectedWidth ||
        (masked && graph.valueWidth(operands[dataIndex + 1]) != expectedWidth))
        return "write data or mask width must match the addressed state width";
    return {};
}

std::string verifySemanticPortMap(const Graph& graph, OperationId op)
{
    const auto attributes = graph.opAttrRange(op);
    const auto names = attributes.find("semanticPortNames");
    const auto nodes = attributes.find("semanticPortNodes");
    if (!names && !nodes) return {};
    if (!names || !nodes) return "semantic port map requires both names and Nodes";
    const auto portNames = names->value().get<std::vector<std::string>>();
    const auto portNodes = nodes->value().get<std::vector<int64_t>>();
    if (!portNames || !portNodes || portNames->size() != portNodes->size())
        return "semantic port map requires equally sized string[] and int[]";
    const auto* tree = graph.semanticTree();
    if (!tree) return "semantic port map requires a SemanticTree";
    const auto members = graph.opSemanticIds(op);
    const std::unordered_set<SemanticId> owners(members.begin(), members.end());
    std::unordered_set<std::string_view> seen;
    for (std::size_t index = 0; index < portNodes->size(); ++index) {
        const auto name = (*portNames)[index];
        if (name.empty() || !seen.insert(name).second)
            return "semantic port map has an empty or duplicate port name";
        const auto node = (*portNodes)[index];
        if (node <= 0 || static_cast<uint64_t>(node) > std::numeric_limits<SemanticId>::max() ||
            !tree->contains(static_cast<SemanticId>(node)))
            return "semantic port map refers to an invalid Node";
        if (!owners.contains(static_cast<SemanticId>(node)))
            return "semantic port map Node is not an operation member";
    }
    return {};
}

class ConstantDefination final : public OpDefination {
public:
    // Produce a literal constant.
    // Pure. CSE and cloning allowed. No operands, one result.
    // Requires the literal text as constValue (string).
    ConstantDefination()
        : OpDefination(constant, "grh.constant", "grh", OpEffect::Pure, true, true, 0, 0, 1, 1, attrs) {}

private:
    static constexpr AttrSchema attrs[]{
        {"constValue", static_cast<std::size_t>(AttrValueKind::String), true},
    };
};

class AddDefination final : public OpDefination {
public:
    // Add two values.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    AddDefination()
        : OpDefination(add, "grh.add", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class SubDefination final : public OpDefination {
public:
    // Subtract rhs from lhs.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    SubDefination()
        : OpDefination(sub, "grh.sub", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class MulDefination final : public OpDefination {
public:
    // Multiply two values.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    MulDefination()
        : OpDefination(mul, "grh.mul", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class DivDefination final : public OpDefination {
public:
    // Divide lhs by rhs.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    DivDefination()
        : OpDefination(div, "grh.div", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class ModDefination final : public OpDefination {
public:
    // Compute the remainder of dividing lhs by rhs.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    ModDefination()
        : OpDefination(mod, "grh.mod", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class EqDefination final : public OpDefination {
public:
    // Compare two values for logical equality.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    EqDefination()
        : OpDefination(eq, "grh.eq", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class NeDefination final : public OpDefination {
public:
    // Compare two values for logical inequality.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    NeDefination()
        : OpDefination(ne, "grh.ne", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class CaseEqDefination final : public OpDefination {
public:
    // Compare two values for case equality, including X and Z.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    CaseEqDefination()
        : OpDefination(caseEq, "grh.caseEq", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class CaseNeDefination final : public OpDefination {
public:
    // Compare two values for case inequality, including X and Z.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    CaseNeDefination()
        : OpDefination(caseNe, "grh.caseNe", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class WildcardEqDefination final : public OpDefination {
public:
    // Compare values for equality with wildcard bits in rhs.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    WildcardEqDefination()
        : OpDefination(wildcardEq, "grh.wildcardEq", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class WildcardNeDefination final : public OpDefination {
public:
    // Compare values for inequality with wildcard bits in rhs.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    WildcardNeDefination()
        : OpDefination(wildcardNe, "grh.wildcardNe", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class LtDefination final : public OpDefination {
public:
    // Test whether lhs is less than rhs.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    LtDefination()
        : OpDefination(lt, "grh.lt", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class LeDefination final : public OpDefination {
public:
    // Test whether lhs is at most rhs.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    LeDefination()
        : OpDefination(le, "grh.le", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class GtDefination final : public OpDefination {
public:
    // Test whether lhs is greater than rhs.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    GtDefination()
        : OpDefination(gt, "grh.gt", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class GeDefination final : public OpDefination {
public:
    // Test whether lhs is at least rhs.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    GeDefination()
        : OpDefination(ge, "grh.ge", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class AndDefination final : public OpDefination {
public:
    // Compute bitwise AND.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    AndDefination()
        : OpDefination(bitAnd, "grh.bitAnd", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class OrDefination final : public OpDefination {
public:
    // Compute bitwise OR.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    OrDefination()
        : OpDefination(bitOr, "grh.bitOr", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class XorDefination final : public OpDefination {
public:
    // Compute bitwise XOR.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    XorDefination()
        : OpDefination(bitXor, "grh.bitXor", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class XnorDefination final : public OpDefination {
public:
    // Compute bitwise XNOR.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    XnorDefination()
        : OpDefination(bitXnor, "grh.bitXnor", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class LogicAndDefination final : public OpDefination {
public:
    // Compute logical AND.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    LogicAndDefination()
        : OpDefination(logicAnd, "grh.logicAnd", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class LogicOrDefination final : public OpDefination {
public:
    // Compute logical OR.
    // Pure. CSE and cloning allowed. Operands [lhs, rhs], one result.
    // No op-specific attribute constraints.
    LogicOrDefination()
        : OpDefination(logicOr, "grh.logicOr", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class ShlDefination final : public OpDefination {
public:
    // Shift value left.
    // Pure. CSE and cloning allowed. Operands [value, shiftAmount], one result.
    // No op-specific attribute constraints.
    ShlDefination()
        : OpDefination(shl, "grh.shl", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class LShrDefination final : public OpDefination {
public:
    // Shift value right with zero fill.
    // Pure. CSE and cloning allowed. Operands [value, shiftAmount], one result.
    // No op-specific attribute constraints.
    LShrDefination()
        : OpDefination(lShr, "grh.lShr", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class AShrDefination final : public OpDefination {
public:
    // Shift value right arithmetically.
    // Pure. CSE and cloning allowed. Operands [value, shiftAmount], one result.
    // No op-specific attribute constraints.
    AShrDefination()
        : OpDefination(aShr, "grh.aShr", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class NotDefination final : public OpDefination {
public:
    // Invert each bit.
    // Pure. CSE and cloning allowed. One input and one result.
    // No op-specific attribute constraints.
    NotDefination()
        : OpDefination(bitNot, "grh.bitNot", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1) {}
};

class LogicNotDefination final : public OpDefination {
public:
    // Compute logical negation.
    // Pure. CSE and cloning allowed. One input and one result.
    // No op-specific attribute constraints.
    LogicNotDefination()
        : OpDefination(logicNot, "grh.logicNot", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1) {}
};

class ReduceAndDefination final : public OpDefination {
public:
    // Reduce the input bits with AND.
    // Pure. CSE and cloning allowed. One input and one result.
    // No op-specific attribute constraints.
    ReduceAndDefination()
        : OpDefination(reduceAnd, "grh.reduceAnd", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1) {}
};

class ReduceOrDefination final : public OpDefination {
public:
    // Reduce the input bits with OR.
    // Pure. CSE and cloning allowed. One input and one result.
    // No op-specific attribute constraints.
    ReduceOrDefination()
        : OpDefination(reduceOr, "grh.reduceOr", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1) {}
};

class ReduceXorDefination final : public OpDefination {
public:
    // Reduce the input bits with XOR.
    // Pure. CSE and cloning allowed. One input and one result.
    // No op-specific attribute constraints.
    ReduceXorDefination()
        : OpDefination(reduceXor, "grh.reduceXor", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1) {}
};

class ReduceNorDefination final : public OpDefination {
public:
    // Reduce the input bits with NOR.
    // Pure. CSE and cloning allowed. One input and one result.
    // No op-specific attribute constraints.
    ReduceNorDefination()
        : OpDefination(reduceNor, "grh.reduceNor", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1) {}
};

class ReduceNandDefination final : public OpDefination {
public:
    // Reduce the input bits with NAND.
    // Pure. CSE and cloning allowed. One input and one result.
    // No op-specific attribute constraints.
    ReduceNandDefination()
        : OpDefination(reduceNand, "grh.reduceNand", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1) {}
};

class ReduceXnorDefination final : public OpDefination {
public:
    // Reduce the input bits with XNOR.
    // Pure. CSE and cloning allowed. One input and one result.
    // No op-specific attribute constraints.
    ReduceXnorDefination()
        : OpDefination(reduceXnor, "grh.reduceXnor", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1) {}
};

class MuxDefination final : public OpDefination {
public:
    // Select one of two values.
    // Pure. CSE and cloning allowed. Operands [cond, trueValue, falseValue], one result.
    // No op-specific attribute constraints.
    MuxDefination()
        : OpDefination(mux, "grh.mux", "grh", OpEffect::Pure, true, true, 3, 3, 1, 1) {}
};

class AssignDefination final : public OpDefination {
public:
    // Forward the source bits into the result's structural view.
    // Pure. CSE and cloning allowed. One source operand and one result.
    // Only the event-staged dialect can mark an unsigned zero extension.
    AssignDefination()
        : OpDefination(assign, "grh.assign", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1) {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        const auto source = graph.opOperands(op).front();
        const auto result = graph.opResults(op).front();
        if (readAttribute<bool>(graph, op, "grhsim.zeroExtend").value_or(false)) {
            const auto scalar = [&](ValueId value) {
                return graph.valueType(value) == ValueType::Logic && graph.valueShape(value).empty() &&
                       graph.valueDomain(value) == LogicDomain::TwoState && !graph.valueSigned(value);
            };
            if (graph.metadata("grhsim.model") != AttributeValue(std::string("event-staged")) ||
                !scalar(source) || !scalar(result) || graph.valueWidth(source) >= graph.valueWidth(result))
                return "grhsim.zeroExtend requires widening unsigned two-state scalars in an event-staged graph";
            return {};
        }
        if (graph.valueWidth(source) != graph.valueWidth(result) ||
            graph.valueType(source) != graph.valueType(result) ||
            graph.valueDomain(source) != graph.valueDomain(result))
            return "grh.assign requires equal widths and compatible kinds";
        return {};
    }
};

class ConcatDefination final : public OpDefination {
public:
    // Concatenate the operands from most to least significant.
    // Pure. CSE and cloning allowed. Zero or more operands, one result.
    // No op-specific attribute constraints.
    ConcatDefination()
        : OpDefination(concat, "grh.concat", "grh", OpEffect::Pure, true, true, 0, any, 1, 1) {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        int64_t width = 0;
        for (const auto operand : graph.opOperands(op)) {
            if (!operand) return {};
            const auto operandWidth = graph.valueWidth(operand);
            if (operandWidth <= 0) return {};
            width += operandWidth;
        }
        if (width > 0 && graph.valueWidth(graph.opResults(op).front()) != width)
            return "grh.concat result width does not match operand width sum " + std::to_string(width);
        return {};
    }
};

class ArrayCreateDefination final : public OpDefination {
public:
    // Construct a shaped array from identically typed elements.
    // Pure. CSE and cloning allowed. One or more elements, one array result.
    // No payload attributes. The verifier permits FIRRTL provenance and GRHSIM scheduling metadata.
    ArrayCreateDefination()
        : OpDefination(arrayCreate, "grh.arrayCreate", "grh", OpEffect::Pure, true, true, 1, any, 1, 1) {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        const auto operands = graph.opOperands(op);
        const auto leaf = graph.valueLogicalType(operands.front());
        const auto result = graph.valueLogicalType(graph.opResults(op).front());
        auto shape = leaf.shape;
        shape.insert(shape.begin(), static_cast<int64_t>(operands.size()));
        for (const auto attr : graph.opAttrRange(op)) {
            const auto name = attr.key();
            if (name == "grhsim.simplify.source" || detail::isFirrtlProvenanceKey(name))
                continue;
            if (!name.starts_with("firrtl.node.") && name != "originModules" &&
                name != "grhsim.partition" && name != "grhsim.sampleBoundary" && name != "grhsim.activity")
                return "grh.arrayCreate does not define attribute " + std::string(name);
        }
        if (leaf.kind != ValueType::Logic || leaf.width <= 0 || result.kind != ValueType::Logic ||
            result.domain != leaf.domain || result.isSigned != leaf.isSigned || result.shape != shape ||
            static_cast<uint64_t>(leaf.width) * operands.size() != static_cast<uint64_t>(result.width) ||
            !std::ranges::all_of(operands, [&](ValueId value) { return graph.sameValueType(value, operands.front()); }))
            return "grh.arrayCreate requires identical Logic element types; result must have width N*W, shape [N]+S and matching signedness/domain";
        return {};
    }
};

class ReplicateDefination final : public OpDefination {
public:
    // Repeat the input bit pattern.
    // Pure. CSE and cloning allowed. One input and one result.
    // Requires rep (integer) for the repetition count.
    ReplicateDefination()
        : OpDefination(replicate, "grh.replicate", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1, attrs) {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        const auto count = readAttribute<int64_t>(graph, op, "rep").value();
        const auto width = graph.valueWidth(graph.opOperands(op).front());
        if (count <= 0 || width <= 0 || count > std::numeric_limits<int32_t>::max() / width ||
            graph.valueWidth(graph.opResults(op).front()) != count * width)
            return "grh.replicate result width does not match replication count and operand width";
        return {};
    }

private:
    static constexpr AttrSchema attrs[]{
        {"rep", static_cast<std::size_t>(AttrValueKind::Int), true},
    };
};

class SliceStaticDefination final : public OpDefination {
public:
    // Extract a bit range from the source.
    // Pure. CSE and cloning allowed. One source operand and one result.
    // The sliceStart and sliceEnd attributes describe inclusive bit bounds.
    SliceStaticDefination()
        : OpDefination(sliceStatic, "grh.sliceStatic", "grh", OpEffect::Pure, true, true, 1, 1, 1, 1) {}
};

class SliceDynamicDefination final : public OpDefination {
public:
    // Extract a fixed-width range using an operand-supplied bit offset.
    // Pure. CSE and cloning allowed. Operands [source, start], one result.
    // The sliceWidth attribute describes the result width.
    SliceDynamicDefination()
        : OpDefination(sliceDynamic, "grh.sliceDynamic", "grh", OpEffect::Pure, true, true, 2, 2, 1, 1) {}
};

class SliceArrayDefination final : public OpDefination {
public:
    // Extract an element or sub-array.
    // Pure. CSE and cloning allowed. Operands [base, index, ...], one result.
    // No op-specific attribute constraints.
    SliceArrayDefination()
        : OpDefination(sliceArray, "grh.sliceArray", "grh", OpEffect::Pure, true, true, 2, any, 1, 1) {}

    std::string verifyInGraph(const Design&, const Graph& graph, OperationId op,
                              const Warning& warning) const override
    {
        const auto operands = graph.opOperands(op);
        const auto base = graph.valueLogicalType(operands.front());
        const auto result = graph.valueLogicalType(graph.opResults(op).front());
        const auto indexCount = operands.size() - 1;
        if (base.shape.empty()) return "grh.sliceArray base must be an array value (non-empty shape)";
        if (indexCount > base.shape.size()) return "grh.sliceArray index count exceeds array rank";
        int64_t width = base.width;
        base.validate();
        for (std::size_t axis = 0; axis < indexCount; ++axis) width /= base.shape[axis];
        if (warning && std::ranges::any_of(operands.subspan(1),
                [&](ValueId index) { return !graph.valueShape(index).empty(); }))
            warning("grh.sliceArray index operand carries a shape (read as flat integer)");
        if (result.width != width) return "grh.sliceArray result width does not match expected sub-array width";
        if (!shapesEqual(result.shape, std::span(base.shape).subspan(indexCount)))
            return "grh.sliceArray result shape does not match expected sub-array shape";
        return {};
    }
};

class LatchDefination final : public OpDefination {
public:
    // Declare a latch.
    // Declaration effect. CSE and cloning disabled. No operands or results.
    // Requires width (integer) and isSigned (boolean).
    LatchDefination()
        : OpDefination(latch, "grh.latch", "grh", OpEffect::Declaration, false, false, 0, 0, 0, 0, attrs) {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        stateLogicalType(graph, op);
        if (readAttribute<std::vector<int64_t>>(graph, op, "shape"))
            return "grh.latch must not carry a shape attr";
        return verifyStateInit(graph, op);
    }

private:
    static constexpr AttrSchema attrs[]{
        {"width", static_cast<std::size_t>(AttrValueKind::Int), true},
        {"isSigned", static_cast<std::size_t>(AttrValueKind::Bool), true},
    };
};

class LatchReadPortDefination final : public OpDefination {
public:
    // Read the current latch value.
    // ReadState effect. CSE and cloning allowed. No operands, one result.
    // Requires latchSymbol (string) to name the latch.
    LatchReadPortDefination()
        : OpDefination(latchReadPort, "grh.latchReadPort", "grh", OpEffect::ReadState, true, true,
                      0, 0, 1, 1, attrs) {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        const auto target = verifyStateTarget(graph, op, latch, "latchSymbol");
        const auto type = stateLogicalType(graph, target);
        const auto actual = graph.valueLogicalType(graph.opResults(op).front());
        if (actual.width != type.width || !matchesStateKind(graph, target, type, actual))
            return "Latch read type differs from the declaration";
        return {};
    }

private:
    static constexpr AttrSchema attrs[]{
        {"latchSymbol", static_cast<std::size_t>(AttrValueKind::String), true},
    };
};

class LatchWritePortDefination final : public OpDefination {
public:
    // Update selected bits of a latch when enabled.
    // WriteState effect. CSE and cloning disabled. Operands [enable, data, mask], no results.
    // Requires latchSymbol (string) and writerOrder (integer) for the target and write priority.
    LatchWritePortDefination()
        : OpDefination(latchWritePort, "grh.latchWritePort", "grh", OpEffect::WriteState, false, false,
                      3, 3, 0, 0, attrs) {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        const auto target = verifyStateTarget(graph, op, latch, "latchSymbol");
        const auto type = stateLogicalType(graph, target);
        if (readAttribute<int64_t>(graph, op, "writerOrder").value() < 0) return "writerOrder must be nonnegative";
        const auto operands = graph.opOperands(op);
        const auto enable = graph.valueLogicalType(operands[0]);
        if (enable.kind != ValueType::Logic || enable.width != 1 || !enable.shape.empty())
            return "Latch enable must be one scalar Logic bit";
        if (graph.valueWidth(operands[1]) != type.width || graph.valueWidth(operands[2]) != type.width)
            return "Latch data/mask width differs from the declaration";
        return {};
    }

private:
    static constexpr AttrSchema attrs[]{
        {"latchSymbol", static_cast<std::size_t>(AttrValueKind::String), true},
        {"writerOrder", static_cast<std::size_t>(AttrValueKind::Int), true},
    };
};

class RegisterDefination final : public OpDefination {
public:
    // Declare a register, optionally shaped.
    // Declaration effect. CSE and cloning disabled. No operands or results.
    // Requires width (integer) and isSigned (boolean).
    RegisterDefination()
        : OpDefination(registerDecl, "grh.registerDecl", "grh", OpEffect::Declaration, false, false, 0, 0, 0, 0, attrs) {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        stateLogicalType(graph, op);
        if (const auto shape = readAttribute<std::vector<int64_t>>(graph, op, "shape"); shape && shape->empty())
            return "grh.registerDecl shape attr must be non-empty when present";
        return verifyStateInit(graph, op);
    }

private:
    static constexpr AttrSchema attrs[]{
        {"width", static_cast<std::size_t>(AttrValueKind::Int), true},
        {"isSigned", static_cast<std::size_t>(AttrValueKind::Bool), true},
    };
};

class RegisterReadPortDefination final : public OpDefination {
public:
    // Read the entire register.
    // ReadState effect. CSE and cloning allowed. No operands, one result.
    // Requires regSymbol (string) to name the register.
    RegisterReadPortDefination()
        : OpDefination(registerReadPort, "grh.registerReadPort", "grh", OpEffect::ReadState, true, true,
                      0, 0, 1, 1, attrs) {}

    std::string verifyInGraph(const Design&, const Graph& graph, OperationId op,
                              const Warning&) const override
    {
        const auto target = verifyStateTarget(graph, op, registerDecl, "regSymbol");
        const auto state = stateLogicalType(graph, target);
        const auto result = graph.valueLogicalType(graph.opResults(op).front());
        if (!matchesStateKind(graph, target, state, result))
            return "read result kind/domain differs from the declaration";

        // A whole read may expose any structural view of the same packed bits.
        if (result.width != state.width) return "grh.registerReadPort result width does not match register width";
        return {};
    }

    std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
    {
        return verifyRegisterCurrentBinding(graph, binding);
    }

private:
    static constexpr AttrSchema attrs[]{
        {"regSymbol", static_cast<std::size_t>(AttrValueKind::String), true},
    };
};

class RegisterReadArrayPortDefination final : public OpDefination {
public:
    // Read an element or sub-array of a register.
    // ReadState effect. CSE and cloning allowed. One or more index operands, one result.
    // Requires regSymbol (string) to name the register.
    RegisterReadArrayPortDefination()
        : OpDefination(registerReadArrayPort, "grh.registerReadArrayPort", "grh", OpEffect::ReadState, true, true,
                      1, any, 1, 1, attrs) {}

    std::string verifyInGraph(const Design&, const Graph& graph, OperationId op,
                              const Warning& warning) const override
    {
        const auto target = verifyStateTarget(graph, op, registerDecl, "regSymbol");
        const auto state = stateLogicalType(graph, target);
        const auto result = graph.valueLogicalType(graph.opResults(op).front());
        if (!matchesStateKind(graph, target, state, result))
            return "read result kind/domain differs from the declaration";

        const auto indices = graph.opOperands(op);
        if (indices.size() > state.shape.size()) return "grh.registerReadArrayPort index count exceeds register rank";
        int64_t width = state.width;
        for (std::size_t axis = 0; axis < indices.size(); ++axis) width /= state.shape[axis];
        if (warning && std::ranges::any_of(indices, [&](ValueId index) { return !graph.valueShape(index).empty(); }))
            warning("grh.registerReadArrayPort index operand carries a shape (read as flat integer)");
        if (result.width != width) return "grh.registerReadArrayPort result width does not match the addressed sub-array width";
        if (!result.shape.empty() && !shapesEqual(result.shape, std::span(state.shape).subspan(indices.size())))
            return "grh.registerReadArrayPort result shape does not match expected sub-array shape";
        return {};
    }

    std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
    {
        return verifyRegisterCurrentBinding(graph, binding);
    }

private:
    static constexpr AttrSchema attrs[]{
        {"regSymbol", static_cast<std::size_t>(AttrValueKind::String), true},
    };
};

class RegisterWritePortDefination final : public OpDefination {
public:
    // Write the entire register.
    // WriteState effect. CSE and cloning disabled. At least 2 operands, no results.
    // Operand order is [enable, data, events...].
    // regSymbol names the register, eventEdge describes the triggers, and writerOrder sets priority.
    RegisterWritePortDefination()
        : OpDefination(registerWritePort, "grh.registerWritePort", "grh", OpEffect::WriteState, false, false,
                      2, any, 0, 0, attrs) {}

    std::string verifyInGraph(const Design&, const Graph& graph, OperationId op,
                              const Warning& warning) const override
    {
        return verifyRegisterWrite(graph, op, warning, RegisterWriteAccess::Whole, /*masked=*/false);
    }

    std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
    {
        return verifyRegisterNextBinding(graph, binding, /*dataSlot=*/1);
    }

private:
    static constexpr AttrSchema attrs[]{
        {"regSymbol", static_cast<std::size_t>(AttrValueKind::String), true},
        {"eventEdge", static_cast<std::size_t>(AttrValueKind::StringList), true},
        {"writerOrder", static_cast<std::size_t>(AttrValueKind::Int), true},
    };
};

class RegisterWriteMaskPortDefination final : public OpDefination {
public:
    // Write selected bits of the register.
    // WriteState effect. CSE and cloning disabled. At least 3 operands, no results.
    // Operand order is [enable, data, mask, events...].
    // regSymbol names the register, eventEdge describes the triggers, and writerOrder sets priority.
    RegisterWriteMaskPortDefination()
        : OpDefination(registerWriteMaskPort, "grh.registerWriteMaskPort", "grh", OpEffect::WriteState, false, false,
                      3, any, 0, 0, attrs) {}

    std::string verifyInGraph(const Design&, const Graph& graph, OperationId op,
                              const Warning& warning) const override
    {
        return verifyRegisterWrite(graph, op, warning, RegisterWriteAccess::Whole, /*masked=*/true);
    }

    std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
    {
        return verifyRegisterNextBinding(graph, binding, /*dataSlot=*/1);
    }

private:
    static constexpr AttrSchema attrs[]{
        {"regSymbol", static_cast<std::size_t>(AttrValueKind::String), true},
        {"eventEdge", static_cast<std::size_t>(AttrValueKind::StringList), true},
        {"writerOrder", static_cast<std::size_t>(AttrValueKind::Int), true},
    };
};

class RegisterWriteArrayPortDefination final : public OpDefination {
public:
    // Write an addressed element or sub-array.
    // WriteState effect. CSE and cloning disabled. At least 3 operands, no results.
    // Operand order is [enable, indices..., data, events...].
    // regSymbol names the register, eventEdge describes the triggers, and writerOrder sets priority.
    RegisterWriteArrayPortDefination()
        : OpDefination(registerWriteArrayPort, "grh.registerWriteArrayPort", "grh", OpEffect::WriteState, false, false,
                      3, any, 0, 0, attrs) {}

    std::string verifyInGraph(const Design&, const Graph& graph, OperationId op,
                              const Warning& warning) const override
    {
        return verifyRegisterWrite(graph, op, warning, RegisterWriteAccess::Indexed, /*masked=*/false);
    }

    std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
    {
        return verifyIndexedRegisterNextBinding(graph, binding, /*dataAndMaskSlots=*/1);
    }

private:
    static constexpr AttrSchema attrs[]{
        {"regSymbol", static_cast<std::size_t>(AttrValueKind::String), true},
        {"eventEdge", static_cast<std::size_t>(AttrValueKind::StringList), true},
        {"writerOrder", static_cast<std::size_t>(AttrValueKind::Int), true},
    };
};

class RegisterWriteArrayMaskPortDefination final : public OpDefination {
public:
    // Write selected bits of an addressed element or sub-array.
    // WriteState effect. CSE and cloning disabled. At least 4 operands, no results.
    // Operand order is [enable, indices..., data, mask, events...].
    // regSymbol names the register, eventEdge describes the triggers, and writerOrder sets priority.
    RegisterWriteArrayMaskPortDefination()
        : OpDefination(registerWriteArrayMaskPort, "grh.registerWriteArrayMaskPort", "grh", OpEffect::WriteState, false, false,
                      4, any, 0, 0, attrs) {}

    std::string verifyInGraph(const Design&, const Graph& graph, OperationId op,
                              const Warning& warning) const override
    {
        return verifyRegisterWrite(graph, op, warning, RegisterWriteAccess::Indexed, /*masked=*/true);
    }

    std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
    {
        return verifyIndexedRegisterNextBinding(graph, binding, /*dataAndMaskSlots=*/2);
    }

private:
    static constexpr AttrSchema attrs[]{
        {"regSymbol", static_cast<std::size_t>(AttrValueKind::String), true},
        {"eventEdge", static_cast<std::size_t>(AttrValueKind::StringList), true},
        {"writerOrder", static_cast<std::size_t>(AttrValueKind::Int), true},
    };
};

class RegisterFillPortDefination final : public OpDefination {
public:
    // Broadcast one element across all positions in the register.
    // WriteState effect. CSE and cloning disabled. At least 2 operands, no results.
    // Operand order is [enable, element, events...].
    // regSymbol names the register, eventEdge describes the triggers, and writerOrder sets priority.
    RegisterFillPortDefination()
        : OpDefination(registerFillPort, "grh.registerFillPort", "grh", OpEffect::WriteState, false, false,
                      2, any, 0, 0, attrs) {}

    std::string verifyInGraph(const Design&, const Graph& graph, OperationId op,
                              const Warning& warning) const override
    {
        return verifyRegisterWrite(graph, op, warning, RegisterWriteAccess::Fill, /*masked=*/false);
    }

    std::string verifySemanticBinding(const Graph& graph, const SemanticBinding& binding) const override
    {
        return verifyRegisterNextBinding(graph, binding, /*dataSlot=*/1);
    }

private:
    static constexpr AttrSchema attrs[]{
        {"regSymbol", static_cast<std::size_t>(AttrValueKind::String), true},
        {"eventEdge", static_cast<std::size_t>(AttrValueKind::StringList), true},
        {"writerOrder", static_cast<std::size_t>(AttrValueKind::Int), true},
    };
};

class InstanceDefination final : public OpDefination {
public:
    // Instantiate a graph in the design.
    // External effect. CSE and cloning disabled. No fixed operand or result bounds.
    // Operands [inputs, inout reads], results [outputs, inout drivers, inout enables].
    // moduleName and the port-name lists describe the target and its connections.
    InstanceDefination()
        : OpDefination(instance, "grh.instance", "grh") {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        return verifySemanticPortMap(graph, op);
    }

    std::string verifyInGraph(const Design&, const Graph& graph, OperationId op,
                              const Warning& warning) const override
    {
        const auto moduleName = readAttribute<std::string>(graph, op, "moduleName");
        if (!moduleName || moduleName->empty()) return "grh.instance requires a non-empty moduleName attr";
        const auto* target = graph.owner().findGraph(*moduleName);
        if (!target) return "grh.instance target graph not found: " + *moduleName;
        const auto inputs = readAttribute<std::vector<std::string>>(graph, op, "inputPortName").value_or(std::vector<std::string>{});
        const auto outputs = readAttribute<std::vector<std::string>>(graph, op, "outputPortName").value_or(std::vector<std::string>{});
        const auto inouts = readAttribute<std::vector<std::string>>(graph, op, "inoutPortName").value_or(std::vector<std::string>{});
        const auto operands = graph.opOperands(op);
        const auto results = graph.opResults(op);
        if (operands.size() != inputs.size() + inouts.size()) return "grh.instance operand count differs from input+inout port count";
        if (results.size() != outputs.size() + 2 * inouts.size()) return "grh.instance result count differs from output+inout port count";

        const auto checkPort = [&](ValueId actual, ValueId expected, const std::string& name,
                                   std::string_view direction) -> std::string {
            if (!actual || !expected) return {};
            const auto width = graph.valueWidth(actual);
            const auto targetWidth = target->valueWidth(expected);
            if (width != targetWidth)
                return "grh.instance " + std::string(direction) + " port " + name + " width mismatch: connection is " +
                       std::to_string(width) + ", target port is " + std::to_string(targetWidth);
            if (warning && !shapesEqual(graph.valueShape(actual), target->valueShape(expected)))
                warning("grh.instance " + std::string(direction) + " port " + name + " shape mismatch: connection is " +
                        shapeText(graph.valueShape(actual)) + ", target port is " + shapeText(target->valueShape(expected)));
            return {};
        };
        for (std::size_t i = 0; i < inputs.size(); ++i)
            if (auto problem = checkPort(operands[i], target->inputPortValue(inputs[i]), inputs[i], "input"); !problem.empty())
                return problem;
        for (std::size_t i = 0; i < outputs.size(); ++i)
            if (auto problem = checkPort(results[i], target->outputPortValue(outputs[i]), outputs[i], "output"); !problem.empty())
                return problem;
        for (std::size_t i = 0; i < inouts.size(); ++i) {
            const auto name = inouts[i];
            const auto targetPorts = target->inoutPorts();
            const auto port = std::ranges::find(targetPorts, name, &InoutPort::name);
            if (port == targetPorts.end()) continue;
            if (auto problem = checkPort(operands[inputs.size() + i], port->in, name, "inout-in"); !problem.empty())
                return problem;
            if (auto problem = checkPort(results[outputs.size() + i], port->out, name, "inout-out"); !problem.empty())
                return problem;
            if (auto problem = checkPort(results[outputs.size() + inouts.size() + i], port->oe, name, "inout-oe"); !problem.empty())
                return problem;
        }
        return {};
    }
};

class BlackboxDefination final : public OpDefination {
public:
    // Instantiate an externally defined module.
    // External effect. CSE and cloning disabled. No fixed operand or result bounds.
    // Operands [inputs, inout reads], results [outputs, inout drivers, inout enables].
    // The module, port-name, and parameter attributes describe the external interface.
    BlackboxDefination()
        : OpDefination(blackbox, "grh.blackbox", "grh") {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        return verifySemanticPortMap(graph, op);
    }
};

class SystemFunctionDefination final : public OpDefination {
public:
    // Call a system function.
    // External effect. CSE and cloning disabled. No fixed operand or result bounds.
    // Operands supply arguments and the result carries the return value.
    // The name and hasSideEffects attributes describe the call.
    SystemFunctionDefination()
        : OpDefination(systemFunction, "grh.systemFunction", "grh") {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        if (const auto attr = graph.opAttrRange(op).find(kHierScope)) {
            const auto scope = attr->value().get<std::string>();
            if (!scope || scope->empty()) return "grh.systemFunction hierScope must be a non-empty string";
        }
        return {};
    }
};

class SystemTaskDefination final : public OpDefination {
public:
    // Invoke a system task.
    // External effect. CSE and cloning disabled. No fixed operand or result bounds.
    // Operands [condition, arguments, events]. The task returns no results.
    // name, eventEdge, procKind, and hasTiming describe the call and its triggering conditions.
    SystemTaskDefination()
        : OpDefination(systemTask, "grh.systemTask", "grh") {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        if (const auto attr = graph.opAttrRange(op).find(kHierScope)) {
            const auto scope = attr->value().get<std::string>();
            if (!scope || scope->empty()) return "grh.systemTask hierScope must be a non-empty string";
        }
        return verifyExemptEvent(graph, op);
    }
};

class DpicImportDefination final : public OpDefination {
public:
    // Declare an imported DPI-C function.
    // Declaration effect. CSE and cloning disabled. No operands or results.
    // The argument and return attributes describe the function signature.
    DpicImportDefination()
        : OpDefination(dpicImport, "grh.dpicImport", "grh", OpEffect::Declaration, false, false, 0, 0, 0, 0) {}
};

class DpicCallDefination final : public OpDefination {
public:
    // Call an imported DPI-C function.
    // External effect. CSE and cloning disabled. No fixed operand or result bounds.
    // Operands [condition, inputs, inouts, events]. Results [return if present, outputs, inout outputs].
    // The import symbol, argument names, event edges, and hasReturn describe the call layout.
    DpicCallDefination()
        : OpDefination(dpicCall, "grh.dpicCall", "grh") {}

    std::string verify(const Graph& graph, OperationId op) const override { return verifyExemptEvent(graph, op); }
};

class XMRReadDefination final : public OpDefination {
public:
    // Read a signal through a cross-module reference.
    // External effect. CSE and cloning disabled. No fixed operand or result bounds.
    // No input operands. The result carries the read value. xmrPath names the target.
    XMRReadDefination()
        : OpDefination(xmrRead, "grh.xmrRead", "grh") {}
};

class XMRWriteDefination final : public OpDefination {
public:
    // Write a signal or state through a cross-module reference.
    // External effect. CSE and cloning disabled. No fixed operand or result bounds.
    // Signal writes take data. Latch writes take [enable, data, mask]. Register writes
    // take [enable, indices..., data, mask, events...]. xmrPath names the target,
    // eventEdge describes the triggers, and there are no results.
    XMRWriteDefination()
        : OpDefination(xmrWrite, "grh.xmrWrite", "grh") {}
};

class CombArrayUpdateDefination final : public OpDefination {
public:
    // Apply updates in order to a shaped array.
    // Pure. CSE and cloning allowed. At least three operands, one array result.
    // Operands start with base then repeat [enable, indices..., data].
    // Requires indexCounts (integer list) for the number of indices in each group.
    CombArrayUpdateDefination()
        : OpDefination(combArrayUpdate, "grh.combArrayUpdate", "grh", OpEffect::Pure, true, true,
                      3, any, 1, 1, attrs) {}

    std::string verify(const Graph& graph, OperationId op) const override
    {
        return verifyLayout(graph, op);
    }

    static std::string verifyLayout(const Graph& graph, OperationId operation)
    {
        try {
            const CombArrayUpdateView view(graph, operation);
            const auto type = graph.valueLogicalType(view.base());
            if (auto problem = checkBase(type); !problem.empty()) return problem;
            const auto results = graph.opResults(operation);
            if (results.size() != 1 || graph.valueLogicalType(results.front()) != type)
                return "result must have the base array's full LogicalType";
            std::size_t ordinal = 0;
            for (const auto entry : view) {
                if (auto problem = checkEntry(graph, type, entry); !problem.empty())
                    return "update " + std::to_string(ordinal) + ": " + problem;
                ++ordinal;
            }
            return {};
        } catch (const std::exception& error) { return error.what(); }
    }

private:
    static constexpr AttrSchema attrs[]{
        {"indexCounts", static_cast<std::size_t>(AttrValueKind::IntList), true},
    };
};

struct GrhOpRegistration {
    GrhOpRegistration()
    {
        static const ConstantDefination defConstant;
        static const AddDefination defAdd;
        static const SubDefination defSub;
        static const MulDefination defMul;
        static const DivDefination defDiv;
        static const ModDefination defMod;
        static const EqDefination defEq;
        static const NeDefination defNe;
        static const CaseEqDefination defCaseEq;
        static const CaseNeDefination defCaseNe;
        static const WildcardEqDefination defWildcardEq;
        static const WildcardNeDefination defWildcardNe;
        static const LtDefination defLt;
        static const LeDefination defLe;
        static const GtDefination defGt;
        static const GeDefination defGe;
        static const AndDefination defAnd;
        static const OrDefination defOr;
        static const XorDefination defXor;
        static const XnorDefination defXnor;
        static const LogicAndDefination defLogicAnd;
        static const LogicOrDefination defLogicOr;
        static const ShlDefination defShl;
        static const LShrDefination defLShr;
        static const AShrDefination defAShr;
        static const NotDefination defNot;
        static const LogicNotDefination defLogicNot;
        static const ReduceAndDefination defReduceAnd;
        static const ReduceOrDefination defReduceOr;
        static const ReduceXorDefination defReduceXor;
        static const ReduceNorDefination defReduceNor;
        static const ReduceNandDefination defReduceNand;
        static const ReduceXnorDefination defReduceXnor;
        static const MuxDefination defMux;
        static const AssignDefination defAssign;
        static const ConcatDefination defConcat;
        static const ArrayCreateDefination defArrayCreate;
        static const ReplicateDefination defReplicate;
        static const SliceStaticDefination defSliceStatic;
        static const SliceDynamicDefination defSliceDynamic;
        static const SliceArrayDefination defSliceArray;
        static const LatchDefination defLatch;
        static const LatchReadPortDefination defLatchReadPort;
        static const LatchWritePortDefination defLatchWritePort;
        static const RegisterDefination defRegister;
        static const RegisterReadPortDefination defRegisterReadPort;
        static const RegisterReadArrayPortDefination defRegisterReadArrayPort;
        static const RegisterWritePortDefination defRegisterWritePort;
        static const RegisterWriteMaskPortDefination defRegisterWriteMaskPort;
        static const RegisterWriteArrayPortDefination defRegisterWriteArrayPort;
        static const RegisterWriteArrayMaskPortDefination defRegisterWriteArrayMaskPort;
        static const RegisterFillPortDefination defRegisterFillPort;
        static const InstanceDefination defInstance;
        static const BlackboxDefination defBlackbox;
        static const SystemFunctionDefination defSystemFunction;
        static const SystemTaskDefination defSystemTask;
        static const DpicImportDefination defDpicImport;
        static const DpicCallDefination defDpicCall;
        static const XMRReadDefination defXMRRead;
        static const XMRWriteDefination defXMRWrite;
        static const CombArrayUpdateDefination defCombArrayUpdate;
        const OpDefination* const definitions[] = {
            &defConstant,
            &defAdd,
            &defSub,
            &defMul,
            &defDiv,
            &defMod,
            &defEq,
            &defNe,
            &defCaseEq,
            &defCaseNe,
            &defWildcardEq,
            &defWildcardNe,
            &defLt,
            &defLe,
            &defGt,
            &defGe,
            &defAnd,
            &defOr,
            &defXor,
            &defXnor,
            &defLogicAnd,
            &defLogicOr,
            &defShl,
            &defLShr,
            &defAShr,
            &defNot,
            &defLogicNot,
            &defReduceAnd,
            &defReduceOr,
            &defReduceXor,
            &defReduceNor,
            &defReduceNand,
            &defReduceXnor,
            &defMux,
            &defAssign,
            &defConcat,
            &defArrayCreate,
            &defReplicate,
            &defSliceStatic,
            &defSliceDynamic,
            &defSliceArray,
            &defLatch,
            &defLatchReadPort,
            &defLatchWritePort,
            &defRegister,
            &defRegisterReadPort,
            &defRegisterReadArrayPort,
            &defRegisterWritePort,
            &defRegisterWriteMaskPort,
            &defRegisterWriteArrayPort,
            &defRegisterWriteArrayMaskPort,
            &defRegisterFillPort,
            &defInstance,
            &defBlackbox,
            &defSystemFunction,
            &defSystemTask,
            &defDpicImport,
            &defDpicCall,
            &defXMRRead,
            &defXMRWrite,
            &defCombArrayUpdate,
        };
        registerOpDefinations(definitions);
        constexpr std::string_view keys[]{
            "argsDirection",
            "argsName",
            "argsSigned",
            "argsType",
            "argsWidth",
            "clkPolarity",
            "constValue",
            "domain",
            "eventEdge",
            "hasReturn",
            "hasSideEffects",
            "hasTiming",
            "hierScope",
            "inArgName",
            "initSpecCounts",
            "initSpecFiles",
            "initSpecFormats",
            "initSpecHasSeeds",
            "initSpecKinds",
            "initSpecRandom",
            "initSpecSeeds",
            "initSpecStarts",
            "initSpecValues",
            "inoutPortName",
            "inputPortName",
            "instanceName",
            "isSigned",
            "latchSymbol",
            "moduleName",
            "name",
            "nonsink",
            "originModules",
            "outArgName",
            "outputPortName",
            "parameterNames",
            "parameterValues",
            "procKind",
            "regSymbol",
            "rep",
            "returnSigned",
            "returnType",
            "returnWidth",
            "shape",
            "sliceEnd",
            "sliceStart",
            "sliceWidth",
            "targetImportSymbol",
            "valueType",
            "width",
            "writerOrder",
            "xmrPath",
        };
        core::detail::registerAttributeKeys(keys);
    }
};

const GrhOpRegistration grhOpRegistration;

} // namespace
} // namespace wolvrix::lib::dialect::grh::op

namespace wolvrix::lib::dialect::grh {

std::string verifyCombArrayUpdate(const Graph& graph, OperationId operation)
{
    return op::CombArrayUpdateDefination::verifyLayout(graph, operation);
}

bool formatUsesHierScope(std::string_view format) noexcept
{
    while (!format.empty()) {
        const auto percent = format.find('%');
        if (percent == std::string_view::npos) return false;
        format.remove_prefix(percent + 1);
        while (!format.empty() && (format.front() == '-' || format.front() == '0'))
            format.remove_prefix(1);
        while (!format.empty() && format.front() >= '0' && format.front() <= '9')
            format.remove_prefix(1);
        if (format.starts_with('.')) {
            format.remove_prefix(1);
            while (!format.empty() && format.front() >= '0' && format.front() <= '9')
                format.remove_prefix(1);
        }
        while (!format.empty() && (format.front() == 'l' || format.front() == 'L' || format.front() == 'z'))
            format.remove_prefix(1);
        if (format.empty()) return false;
        const char conv = format.front();
        format.remove_prefix(1);
        if (conv == 'm' || conv == 'M') return true;
    }
    return false;
}

bool operationMayUseHierScope(const core::Graph& graph, core::OperationId operation)
{
    const auto kind = graph.opKind(operation);
    if (kind != op::systemTask && kind != op::systemFunction) return false;
    const auto nameAttr = core::readAttribute<std::string>(graph, operation, "name");
    if (!nameAttr || nameAttr->empty()) return false;
    std::string_view name = *nameAttr;
    if (name.starts_with('$')) name.remove_prefix(1);

    const auto operands = graph.opOperands(operation);
    std::size_t formatIndex = 0;
    std::size_t argEnd = operands.size();
    if (kind == op::systemFunction) {
        if (name != "sformatf" && name != "psprintf") return false;
        formatIndex = 0;
    } else {
        const auto edges = graph.opAttrRange(operation).find("eventEdge");
        const std::size_t eventCount = edges && edges->value().get<core::StringListView>()
            ? edges->value().get<core::StringListView>()->size() : 0;
        if (operands.size() <= 1 + eventCount) return false;
        argEnd = operands.size() - eventCount;
        if (name == "display" || name == "write" || name == "strobe" || name == "monitor" ||
            name == "info" || name == "warning" || name == "error" || name == "firrtl_printf") {
            formatIndex = 1;
        } else if (name == "fwrite" || name == "fdisplay" || name == "fstrobe" || name == "fmonitor") {
            formatIndex = 2;
        } else if (name == "fatal" || name == "finish" || name == "stop") {
            formatIndex = graph.valueType(operands[1]) == core::ValueType::Logic ? 2 : 1;
        } else {
            return false;
        }
    }
    if (formatIndex >= argEnd) return false;
    const auto fmtValue = operands[formatIndex];
    if (graph.valueType(fmtValue) != core::ValueType::String) return false;
    const auto def = graph.valueDef(fmtValue);
    if (def && graph.opKind(def) == op::constant && graph.opOperands(def).empty()) {
        if (const auto attr = graph.opAttrRange(def).find("constValue")) {
            if (const auto text = attr->value().get<std::string>())
                return formatUsesHierScope(*text);
        }
    }
    return true;
}

std::string composeHierScope(std::string_view parentScope, std::string_view childScope)
{
    if (parentScope.empty()) return std::string(childScope);
    if (childScope.empty()) return std::string(parentScope);
    std::string out;
    out.reserve(parentScope.size() + 1 + childScope.size());
    out.append(parentScope);
    out.push_back('.');
    out.append(childScope);
    return out;
}

} // namespace wolvrix::lib::dialect::grh
