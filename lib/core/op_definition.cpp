#include "core/op_definition.hpp"

#include <array>
#include <stdexcept>

namespace wolvrix::lib::core {
namespace {
    struct Registry {
        std::unordered_map<OperationKind, const OpDefination*> byKind;
        // The built-in dialects occupy the first two 64K ranges. Keep
        // arbitrary extension kinds in the general registry.
        std::array<std::array<const OpDefination*, 256>, 2> common{};
        std::unordered_map<std::string_view, const OpDefination*> byName;
    };

    Registry& registry()
    {
        static Registry value;
        return value;
    }

}

void registerOpDefinations(std::span<const OpDefination* const> definitions)
{
    auto& entries = registry();
    std::unordered_set<OperationKind> kinds;
    std::unordered_set<std::string_view> names;
    for (const OpDefination* definition : definitions) {
        if (!definition || definition->kind == OperationKind{} || definition->name.empty() ||
            definition->dialect.empty() || entries.byKind.contains(definition->kind) ||
            entries.byName.contains(definition->name) || !kinds.insert(definition->kind).second ||
            !names.insert(definition->name).second)
            throw std::logic_error("Invalid or duplicate operation definition");
    }
    for (const OpDefination* definition : definitions) {
        entries.byKind.emplace(definition->kind, definition);
        const auto id = static_cast<uint32_t>(definition->kind);
        if ((id & ~0x100ffu) == 0) entries.common[id >> 16][id & 255] = definition;
        entries.byName.emplace(definition->name, definition);
    }
}

const OpDefination* findOpDefinition(OperationKind kind) noexcept
{
    const auto id = static_cast<uint32_t>(kind);
    if ((id & ~0x100ffu) == 0) return registry().common[id >> 16][id & 255];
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


std::string verifyOpDefinition(const Graph& graph, OperationId operation)
{
    const auto* definition = findOpDefinition(graph.opKind(operation));
    if (!definition) return "Unknown operation kind";
    const auto unbounded = std::numeric_limits<std::size_t>::max();
    const bool checkOperands = definition->minOperands != 0 || definition->maxOperands != unbounded;
    const bool checkResults = definition->minResults != 0 || definition->maxResults != unbounded;
    const auto operandCount = checkOperands ? graph.opOperands(operation).size() : 0;
    const auto resultCount = checkResults ? graph.opResults(operation).size() : 0;
    if ((checkOperands && (operandCount < definition->minOperands || operandCount > definition->maxOperands)) ||
        (checkResults && (resultCount < definition->minResults || resultCount > definition->maxResults)))
        return std::string(definition->name) + ": invalid operand/result count";
    if (!definition->attributes.empty()) {
        const auto attrs = graph.opAttrRange(operation);
        for (const AttrSchema& schema : definition->attributes)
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
        return definition->verify(graph, operation);
    }
    catch (const std::exception& error)
    {
        return std::string(definition->name) + ": " + error.what();
    }
}

OpEffect operationEffect(const Graph& graph, OperationId operation)
{
    const auto* definition = findOpDefinition(graph.opKind(operation));
    if (!definition) throw std::runtime_error("Effects are unknown for an unregistered operation");
    return definition->effectFor(graph, operation);
}


bool canCseOperation(const Graph& graph, OperationId operation)
{
    const auto* definition = findOpDefinition(graph.opKind(operation));
    if (!definition || !definition->canCse) return false;
    const auto effect = definition->effectFor(graph, operation);
    return effect == OpEffect::Pure || effect == OpEffect::ReadState;
}

bool canCloneOperation(const Graph& graph, OperationId operation)
{
    const auto* definition = findOpDefinition(graph.opKind(operation));
    if (!definition || !definition->canClone) return false;
    const auto effect = definition->effectFor(graph, operation);
    return effect == OpEffect::Pure || effect == OpEffect::ReadState;
}

} // namespace wolvrix::lib::core
