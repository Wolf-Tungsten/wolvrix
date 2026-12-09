#ifndef WOLVRIX_TRANSFORM_REPCUT_PGO_IDENTITY_HPP
#define WOLVRIX_TRANSFORM_REPCUT_PGO_IDENTITY_HPP

#include "core/detail/repcut_pgo_provenance.hpp"
#include "core/wolvrix.hpp"

#include <cstdint>
#include <string_view>

namespace wolvrix::lib::transform::repcut_pgo
{
    using core::detail::repcut_pgo::kOperationIdentityAttr;
    using core::detail::repcut_pgo::kValueIdentityAttr;

    inline uint64_t hashSymbol(std::string_view symbol) noexcept
    {
        uint64_t hash = 0xcbf29ce484222325ULL;
        for (unsigned char byte : symbol)
        {
            hash ^= byte;
            hash *= 0x100000001b3ULL;
        }
        return hash;
    }

    // Separate loads of the same GRHB restore the same operation and value serials.
    // Capture these keys before partitioning can assign different identities.
    inline uint64_t operationIdentity(const core::Graph &graph, core::OperationId operation)
    {
        const auto symbol = graph.symbolText(graph.operationSymbol(operation));
        return symbol.empty() ? (UINT64_C(0x6772686f00000000) | operation.index) : hashSymbol(symbol);
    }

    inline uint64_t valueIdentity(const core::Graph &graph, core::ValueId value)
    {
        const auto symbol = graph.symbolText(graph.valueSymbol(value));
        return symbol.empty() ? (UINT64_C(0x6772687600000000) | value.index) : hashSymbol(symbol);
    }
}

#endif // WOLVRIX_TRANSFORM_REPCUT_PGO_IDENTITY_HPP
