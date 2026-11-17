#include "core/op_descriptor.hpp"
#include "core/comb_array_update.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace wolvrix::lib::grh {
namespace {
    struct Registry {
        std::unordered_map<OperationKind, const OpDescriptor*> byKind;
        std::unordered_map<std::string_view, const OpDescriptor*> byName;
        std::unordered_map<std::string_view, uint32_t> versions;
    };

    Registry& registry()
    {
        static Registry value;
        return value;
    }

    const auto& builtinDescriptors()
    {
        static const auto table = [] {
            std::array<OpDescriptor, static_cast<std::size_t>(OperationKind::kCombArrayUpdate) + 1> result{};
            for (std::size_t i = 0; i < result.size(); ++i)
            {
                const auto kind = static_cast<OperationKind>(i);
                OpEffect effect = OpEffect::Pure;
                switch (kind)
                {
                case OperationKind::kRegister:
                case OperationKind::kLatch:
                case OperationKind::kDpicImport: effect = OpEffect::Declaration; break;
                case OperationKind::kRegisterReadPort:
                case OperationKind::kRegisterReadArrayPort:
                case OperationKind::kLatchReadPort: effect = OpEffect::ReadState; break;
                case OperationKind::kRegisterWritePort:
                case OperationKind::kRegisterWriteMaskPort:
                case OperationKind::kRegisterWriteArrayPort:
                case OperationKind::kRegisterWriteArrayMaskPort:
                case OperationKind::kRegisterFillPort:
                case OperationKind::kLatchWritePort: effect = OpEffect::WriteState; break;
                case OperationKind::kSystemTask:
                case OperationKind::kSystemFunction:
                case OperationKind::kDpicCall:
                case OperationKind::kInstance:
                case OperationKind::kBlackbox:
                case OperationKind::kXMRRead:
                case OperationKind::kXMRWrite: effect = OpEffect::External; break;
                default: break;
                }
                result[i] = {kind, toString(kind), "grh", kind == OperationKind::kCombArrayUpdate ? 4u : 2u, effect,
                             effect == OpEffect::Pure || effect == OpEffect::ReadState,
                             effect == OpEffect::Pure || effect == OpEffect::ReadState};
            }
            static const std::array<AttrSchema, 1> arrayUpdateAttrs{{
                {"indexCounts", static_cast<std::size_t>(AttrValueKind::IntList), true}}};
            auto& update = result[static_cast<std::size_t>(OperationKind::kCombArrayUpdate)];
            update.minOperands = 3;
            update.minResults = update.maxResults = 1;
            update.attributes = arrayUpdateAttrs;
            update.verify = verifyCombArrayUpdate;
            return result;
        }();
        return table;
    }
}

void registerOpDescriptors(std::span<const OpDescriptor> descriptors)
{
    auto& entries = registry();
    for (const OpDescriptor& descriptor : descriptors)
    {
        if (static_cast<unsigned>(descriptor.kind) <= static_cast<unsigned>(OperationKind::kCombArrayUpdate) ||
            descriptor.name.empty() || descriptor.dialect.empty() || descriptor.dialect == "grh" ||
            descriptor.version == 0 || entries.byKind.contains(descriptor.kind) ||
            entries.byName.contains(descriptor.name))
            throw std::logic_error("Invalid or duplicate dialect descriptor");
        const auto [version, inserted] = entries.versions.emplace(descriptor.dialect, descriptor.version);
        if (!inserted && version->second != descriptor.version)
            throw std::logic_error("Conflicting dialect versions");
        entries.byKind.emplace(descriptor.kind, &descriptor);
        entries.byName.emplace(descriptor.name, &descriptor);
    }
}

const OpDescriptor* findOpDescriptor(OperationKind kind) noexcept
{
    const auto index = static_cast<std::size_t>(kind);
    if (index <= static_cast<std::size_t>(OperationKind::kCombArrayUpdate))
        return &builtinDescriptors()[index];
    const auto& entries = registry().byKind;
    const auto it = entries.find(kind);
    return it == entries.end() ? nullptr : it->second;
}

std::optional<OperationKind> findDialectOperation(std::string_view name) noexcept
{
    const auto& entries = registry().byName;
    const auto it = entries.find(name);
    if (it == entries.end()) return std::nullopt;
    return it->second->kind;
}

std::optional<uint32_t> dialectVersion(std::string_view dialect) noexcept
{
    if (dialect == "grh") return 4;
    const auto& versions = registry().versions;
    const auto it = versions.find(dialect);
    if (it == versions.end()) return std::nullopt;
    return it->second;
}

std::map<std::string, uint32_t> requiredDialects(const Graph& graph)
{
    std::map<std::string, uint32_t> result{{"grh", 4}};
    for (const OperationId operation : graph.operations())
    {
        const auto* descriptor = findOpDescriptor(graph.opKind(operation));
        if (!descriptor) throw std::runtime_error("Cannot store an unknown operation kind");
        result.emplace(descriptor->dialect, descriptor->version);
    }
    return result;
}

std::string verifyOpDescriptor(const Graph& graph, OperationId operation)
{
    const auto* descriptor = findOpDescriptor(graph.opKind(operation));
    if (!descriptor) return "Unknown operation kind";
    const auto unbounded = std::numeric_limits<std::size_t>::max();
    const bool checkOperands = descriptor->minOperands != 0 || descriptor->maxOperands != unbounded;
    const bool checkResults = descriptor->minResults != 0 || descriptor->maxResults != unbounded;
    const auto operandCount = checkOperands ? graph.opOperands(operation).size() : 0;
    const auto resultCount = checkResults ? graph.opResults(operation).size() : 0;
    if ((checkOperands && (operandCount < descriptor->minOperands || operandCount > descriptor->maxOperands)) ||
        (checkResults && (resultCount < descriptor->minResults || resultCount > descriptor->maxResults)))
        return std::string(descriptor->name) + ": invalid operand/result count";
    if (!descriptor->attributes.empty()) {
        const auto attrs = graph.opAttrRange(operation);
        for (const AttrSchema& schema : descriptor->attributes)
        {
            const auto entry = attrs.find(schema.name);
            if (!entry)
            {
                if (schema.required) return "Missing attribute " + std::string(schema.name);
            }
            else if (static_cast<std::size_t>(entry->value().kind()) != schema.variantIndex)
                return "Wrong attribute type for " + std::string(schema.name);
        }
    }
    try
    {
        return descriptor->verify ? descriptor->verify(graph, operation) : std::string();
    }
    catch (const std::exception& error)
    {
        return std::string(descriptor->name) + ": " + error.what();
    }
}

OpEffect operationEffect(const Graph& graph, OperationId operation)
{
    const auto* descriptor = findOpDescriptor(graph.opKind(operation));
    if (!descriptor) throw std::runtime_error("Effects are unknown for an unregistered operation");
    return descriptor->effectFor ? descriptor->effectFor(graph, operation) : descriptor->effect;
}

bool hasDialectOperations(const Graph& graph)
{
    if (graph.metadata("grhsim.stage")) return true;
    for (const OperationId operation : graph.operations())
    {
        const auto* descriptor = findOpDescriptor(graph.opKind(operation));
        if (!descriptor || descriptor->dialect != "grh") return true;
    }
    return false;
}

bool canCseOperation(const Graph& graph, OperationId operation)
{
    const auto* descriptor = findOpDescriptor(graph.opKind(operation));
    if (!descriptor || !descriptor->canCse) return false;
    const auto effect = operationEffect(graph, operation);
    return effect == OpEffect::Pure || effect == OpEffect::ReadState;
}

bool canCloneOperation(const Graph& graph, OperationId operation)
{
    const auto* descriptor = findOpDescriptor(graph.opKind(operation));
    if (!descriptor || !descriptor->canClone) return false;
    const auto effect = operationEffect(graph, operation);
    return effect == OpEffect::Pure || effect == OpEffect::ReadState;
}

} // namespace wolvrix::lib::grh
