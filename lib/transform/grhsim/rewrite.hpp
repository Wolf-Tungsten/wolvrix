#ifndef WOLVRIX_TRANSFORM_GRHSIM_REWRITE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_REWRITE_HPP

#include "../rewrite.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim/validation.hpp"
#include "core/transform.hpp"
#include "ingest/node_attributes.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>

namespace wolvrix::lib::transform::grhsim::detail {
using namespace core;
using Owner = std::vector<std::string>;
using ::wolvrix::lib::transform::detail::constantBits;
using ::wolvrix::lib::transform::detail::encode;
using ::wolvrix::lib::transform::detail::replaceOperands;

inline Graph& selectGraph(Design& design, std::string_view top) {
    if (top.empty()) {
        if (design.topGraphs().size() != 1) throw std::invalid_argument("Select exactly one top graph with -top");
        top = design.topGraphs()[0];
    }
    auto* graph = design.findGraph(top);
    if (!graph) throw std::invalid_argument("Top graph does not exist: " + std::string(top));
    return *graph;
}

inline Owner owner(const Graph& graph, OperationId op) {
    return core::readAttribute<Owner>(graph, op, kPartition).value_or(Owner{});
}

// Valid only until graph mutation. Never persist this view in a session slot.
inline StringListView ownerView(const Graph& graph, OperationId op) {
    for (const auto entry : graph.opAttrRange(op)) if (entry.key() == kPartition) {
        if (const auto path = entry.value().get<Owner>()) return *path;
        throw std::invalid_argument("Wrong attribute type: " + std::string(kPartition));
    }
    return {};
}

template <typename Left, typename Right>
inline bool sameOwner(const Left& left, const Right& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) if (left[i] != right[i]) return false;
    return true;
}

template <typename Left, typename Right>
inline bool ownerLess(const Left& left, const Right& right) {
    const auto common = std::min(left.size(), right.size());
    for (std::size_t i = 0; i < common; ++i) {
        if (left[i] != right[i]) return left[i] < right[i];
    }
    return left.size() < right.size();
}

struct OwnerLess {
    using is_transparent = void;
    template <typename Left, typename Right>
    bool operator()(const Left& left, const Right& right) const { return ownerLess(left, right); }
};

inline Owner copyOwner(StringListView path) {
    Owner result;
    result.reserve(path.size());
    for (const auto component : path) result.emplace_back(component);
    return result;
}

inline ValueId makeOperation(Graph& graph, OperationId source, OperationKind kind,
                             const LogicalType& type, std::span<const ValueId> operands,
                             std::string_view transformName = "grh-transform") {
    const auto op = graph.createOperation(kind);
    const auto result = graph.createValue(type);
    for (const auto input : operands) graph.addOperand(op, input);
    graph.addResult(op, result);
    if (const auto partition = core::readAttribute<Owner>(graph, source, kPartition)) graph.setAttr(op, kPartition, *partition);
    core::detail::inheritOrigin(graph, op, {source});
    graph.mergeOpSemanticIds(op, source);
    if (const auto sourceResults = graph.opResults(source); !sourceResults.empty())
        graph.mergeValueSemanticIds(result, sourceResults.front());
    ingest::node::copyMembers(graph, source, op);
    if (ingest::node::annotated(graph, source)) {
        if (const auto clone = graph.opAttrRange(source).find("grhsim.nodeClone"))
            graph.setAttrView(op, "grhsim.nodeClone", clone->value());
    }
    graph.setOpSrcLoc(op, core::detail::makeTransformSrcLoc(transformName));
    return result;
}

inline std::string expressionKey(const Graph& graph, OperationId op, bool history = false) {
    std::ostringstream out;
    out << static_cast<unsigned>(graph.opKind(op)) << ';';
    for (const auto value : graph.opOperands(op)) {
        out << value.index << ',' << value.generation << ';';
        encode(out, graph.valueLogicalType(value));
    }
    out << '/';
    for (const auto value : graph.opResults(op)) encode(out, graph.valueLogicalType(value));
    std::vector<AttrRef> attrs;
    for (const auto entry : graph.opAttrRange(op)) {
        if (entry.key() == kPartition || entry.key() == core::detail::kOriginModulesKey || entry.key() == "grhsim.nodeClone" || ingest::node::isAttribute(entry.key()) ||
            (history && entry.key() == "prevInitFallback")) continue;
        attrs.push_back(entry);
    }
    std::sort(attrs.begin(), attrs.end(), [](const auto a, const auto b) { return a.key() < b.key(); });
    for (const auto entry : attrs) {
        out << entry.key().size() << ':' << entry.key();
        if (history && entry.key() == "prevInit")
            encode(out, AttributeValue(slang::SVInt::fromString(entry.value().asString()).toString()));
        else encode(out, entry.value());
    }
    return out.str();
}

} // namespace wolvrix::lib::transform::grhsim::detail
#endif
