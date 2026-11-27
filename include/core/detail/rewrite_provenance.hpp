#pragma once

#include "core/wolvrix.hpp"

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wolvrix::lib::core::detail {

inline SrcLoc makeTransformSrcLoc(std::string_view passId, std::string_view note = {})
{
    SrcLoc loc{};
    loc.origin = "transform";
    loc.pass = std::string(passId);
    loc.note = std::string(note);
    return loc;
}

// `originModules` records the `$`-joined source module instance paths of
// each op's defining logic (def-site only, never data-dependency
// propagation). Merges/shares take the ordered-dedup union; clones carry
// it for free with the other attrs. Stamped by hier-flatten; pass-synth
// ops inherit it from their primary source op(s) via inheritOrigin.
inline constexpr std::string_view kOriginModulesKey = "originModules";

inline std::optional<std::vector<std::string>> getOriginModules(
    const Graph &graph,
    OperationId op)
{
    // Graph has no lean single-attr accessor; the span scan is cheap
    // (attribute lists are short) and keeps callers off fat Operation.
    for (const auto kv : graph.opAttrRange(op))
    {
        if (kv.key() != kOriginModulesKey)
        {
            continue;
        }
        if (const auto values = kv.value().get<std::vector<std::string>>())
        {
            return std::vector<std::string>(values->begin(), values->end());
        }
        return std::nullopt;
    }
    return std::nullopt;
}

inline void appendOriginModule(std::vector<std::string> &origins, std::string_view module)
{
    if (module.empty())
    {
        return;
    }
    if (std::find(origins.begin(), origins.end(), module) == origins.end())
    {
        origins.emplace_back(module);
    }
}

inline void appendOriginModules(std::vector<std::string> &origins,
                                const std::vector<std::string> &extra)
{
    for (const std::string &module : extra)
    {
        appendOriginModule(origins, module);
    }
}

inline void prependOriginModule(std::vector<std::string> &origins, std::string_view module)
{
    if (module.empty())
    {
        return;
    }
    if (std::find(origins.begin(), origins.end(), module) != origins.end())
    {
        return;
    }
    origins.insert(origins.begin(), std::string(module));
}

// Ordered-dedup union of `extra` into op's originModules; sets the attr
// when absent and removes it when the union is empty. Returns true when
// the attribute changed.
inline bool mergeOriginModules(Graph &graph,
                               OperationId op,
                               const std::vector<std::string> &extra)
{
    if (extra.empty()) return false;
    std::optional<StringListView> current;
    for (const auto attribute : graph.opAttrRange(op))
        if (attribute.key() == kOriginModulesKey) {
            current = attribute.value().get<std::vector<std::string>>();
            break;
        }
    // Shared constants/expressions can have thousands of origin paths.
    // Most reuses add no path: inspect borrowed data before copying it.
    const auto missing = [&](const auto& module) {
        return !module.empty() && (!current || std::find(current->begin(), current->end(), module) == current->end());
    };
    if (std::none_of(extra.begin(), extra.end(), missing)) return false;
    std::vector<std::string> merged;
    if (current) merged.assign(current->begin(), current->end());
    const std::size_t before = merged.size();
    appendOriginModules(merged, extra);
    if (merged.empty())
    {
        if (before == 0)
        {
            return false;
        }
        return graph.eraseAttr(op, kOriginModulesKey);
    }
    if (merged.size() == before)
    {
        return false;
    }
    graph.setAttr(op, kOriginModulesKey, std::move(merged));
    return true;
}

// Union of all source ops' originModules onto newOp; a fully sourceless
// synthesis (fresh guard/const) keeps the attr absent.
inline void inheritOrigin(Graph &graph,
                          OperationId newOp,
                          std::initializer_list<OperationId> srcOps)
{
    std::vector<std::string> merged;
    for (const OperationId src : srcOps)
    {
        if (!src.valid())
        {
            continue;
        }
        if (const auto origins = getOriginModules(graph, src))
        {
            appendOriginModules(merged, *origins);
        }
        // Keep operation-level provenance with the synthesized operation.
        // Value-level SemanticTree identities are shape-dependent and are
        // transferred explicitly by each rewrite (for example
        // mergeOrigins/makeOperation); copying every source result here
        // would incorrectly keep an aggregate declaration alive when a
        // split view selects an unrelated scalar element.
        graph.mergeOpSemanticIds(newOp, src);
    }
    if (!merged.empty())
    {
        graph.setAttr(newOp, kOriginModulesKey, std::move(merged));
    }
}

} // namespace wolvrix::lib::core::detail
