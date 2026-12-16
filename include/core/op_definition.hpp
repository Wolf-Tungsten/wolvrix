#ifndef WOLVRIX_OP_DEFINITION_HPP
#define WOLVRIX_OP_DEFINITION_HPP

#include "core/wolvrix.hpp"

#include <functional>
#include <limits>

namespace wolvrix::lib::core {

enum class OpEffect { Pure, Declaration, ReadState, WriteState, History, External };

struct AttrSchema {
    std::string_view name;
    std::size_t variantIndex;
    bool required = false;
};

class OpDefination {
public:
    using Warning = std::function<void(std::string)>;
    static constexpr std::size_t unbounded = std::numeric_limits<std::size_t>::max();

    OpDefination(OperationKind kind, std::string_view name, std::string_view dialect,
                 OpEffect effect = OpEffect::External, bool canCse = false, bool canClone = false,
                 std::size_t minOperands = 0, std::size_t maxOperands = unbounded,
                 std::size_t minResults = 0, std::size_t maxResults = unbounded,
                 std::span<const AttrSchema> attributes = {})
        : kind(kind), name(name), dialect(dialect), effect(effect), canCse(canCse), canClone(canClone),
          minOperands(minOperands), maxOperands(maxOperands), minResults(minResults), maxResults(maxResults),
          attributes(attributes)
    {
    }

    virtual ~OpDefination() = default;
    virtual std::string verify(const Graph&, OperationId) const { return {}; }
    virtual std::string verifyInGraph(const Design&, const Graph&, OperationId,
                                      const Warning& = {}) const { return {}; }
    virtual std::string verifySemanticBinding(const Graph&, const SemanticBinding&) const { return {}; }
    virtual OpEffect effectFor(const Graph&, OperationId) const { return effect; }

    OperationKind kind;
    std::string_view name;
    std::string_view dialect;
    OpEffect effect;
    bool canCse;
    bool canClone;
    std::size_t minOperands;
    std::size_t maxOperands;
    std::size_t minResults;
    std::size_t maxResults;
    std::span<const AttrSchema> attributes;
};

// Register definitions before processing graphs. Definitions and schemas have static lifetime.
void registerOpDefinations(std::span<const OpDefination* const> definitions);
const OpDefination* findOpDefinition(OperationKind kind) noexcept;
std::optional<OperationKind> findDialectOperation(std::string_view name) noexcept;
std::string verifyOpDefinition(const Graph& graph, OperationId operation);
OpEffect operationEffect(const Graph& graph, OperationId operation);
bool canCseOperation(const Graph& graph, OperationId operation);
bool canCloneOperation(const Graph& graph, OperationId operation);

} // namespace wolvrix::lib::core

#endif
