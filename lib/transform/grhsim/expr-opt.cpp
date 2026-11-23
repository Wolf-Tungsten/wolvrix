#include "transform/grhsim/expr-opt.hpp"

#include "rewrite.hpp"
#include "transform/node_evolution.hpp"
#include "transform/verify.hpp"

#include <algorithm>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>

namespace wolvrix::lib::transform::grhsim {
namespace {
using namespace grh;

void requireGrhWhole(Graph& graph)
{
    // F22 runs on ordinary GRH, before grh-to-grhsim lowers state/event
    // operations.  A converted graph is already past this boundary.
    if (graph.metadata(kStage))
        throw std::invalid_argument("expr-opt requires an unpartitioned GRH graph before grh-to-grhsim");
    for (const auto op : graph.operations())
        if (attribute<std::vector<std::string>>(graph, op, kPartition))
            throw std::invalid_argument("expr-opt requires an unpartitioned GRH graph");
}

void verifyWhole(Graph& graph)
{
    if (const auto problem = verifyGraph(graph); !problem.empty()) throw std::invalid_argument(problem);
    for (const auto op : graph.operations())
        if (const auto problem = verifyOpDescriptor(graph, op); !problem.empty())
            throw std::invalid_argument(problem);
    if (const auto problems = graph.validateSemanticTree(); !problems.empty())
        throw std::invalid_argument(problems.front());
    if (const auto problems = graph.validateSemanticBindings(); !problems.empty())
        throw std::invalid_argument(problems.front());
}

struct ValuePairLess {
    bool operator()(const std::pair<ValueId, ValueId>& left,
                    const std::pair<ValueId, ValueId>& right) const noexcept {
        const auto less = [](ValueId a, ValueId b) {
            return a.index < b.index || (a.index == b.index && a.generation < b.generation);
        };
        return less(left.first, right.first) ||
            (left.first == right.first && less(left.second, right.second));
    }
};

using ValuePairSet = std::set<std::pair<ValueId, ValueId>, ValuePairLess>;

bool sameOperation(const Graph& graph, OperationId left, OperationId right, bool twoState)
{
    if (left == right) return true;
    if (!left || !right || graph.opKind(left) != graph.opKind(right)) return false;
    // Distinct state samples, calls and external operations are not equal
    // merely because their operands and attributes happen to be identical.
    if (operationEffect(graph, left) != OpEffect::Pure || operationEffect(graph, right) != OpEffect::Pure)
        return false;
    const auto leftResults = graph.opResults(left), rightResults = graph.opResults(right);
    if (leftResults.size() != rightResults.size()) return false;
    for (std::size_t i = 0; i < leftResults.size(); ++i)
        if (graph.valueLogicalType(leftResults[i]) != graph.valueLogicalType(rightResults[i])) return false;
    if (graph.opKind(left) == OperationKind::kConstant) {
        if (leftResults.size() != 1) return false;
        auto leftBits = detail::constantBits(graph, leftResults[0]);
        auto rightBits = detail::constantBits(graph, rightResults[0]);
        if (!leftBits || !rightBits) return false;
        if (twoState) {
            leftBits->flattenUnknowns();
            rightBits->flattenUnknowns();
        }
        if (!exactlyEqual(*leftBits, *rightBits)) return false;
    }
    const auto leftArgs = graph.opOperands(left), rightArgs = graph.opOperands(right);
    if (leftArgs.size() != rightArgs.size()) return false;
    // Source locations, node hints, owner paths and origin lists are
    // provenance, not expression-tree content.
    std::vector<std::pair<std::string_view, std::string>> leftAttrs, rightAttrs;
    const auto collect = [](const Graph& graph, OperationId op,
                            std::vector<std::pair<std::string_view, std::string>>& out) {
        for (const auto attr : graph.opAttrRange(op))
            if (!(graph.opKind(op) == OperationKind::kConstant && attr.key() == "constValue") &&
                attr.key() != kPartition && attr.key() != kOriginModulesKey && attr.key() != "grhsim.nodeClone" &&
                !ingest::node::isAttribute(attr.key())) {
                std::ostringstream encoded;
                detail::encode(encoded, attr.value());
                out.emplace_back(attr.key(), encoded.str());
            }
        std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    };
    collect(graph, left, leftAttrs); collect(graph, right, rightAttrs);
    if (leftAttrs != rightAttrs) return false;
    return true;
}

bool sameValue(const Graph& graph, ValueId left, ValueId right, bool twoState)
{
    struct Work { ValueId left, right; bool exit = false; };
    std::vector<Work> pending{{left, right}};
    ValuePairSet active, complete;
    while (!pending.empty()) {
        const auto work = pending.back(); pending.pop_back();
        if (work.left == work.right) continue;
        const auto pair = std::make_pair(work.left, work.right);
        if (work.exit) { active.erase(pair); complete.insert(pair); continue; }
        if (complete.contains(pair)) continue;
        if (!work.left || !work.right ||
            graph.valueLogicalType(work.left) != graph.valueLogicalType(work.right) ||
            !active.insert(pair).second) return false;
        const auto leftDef = graph.valueDef(work.left), rightDef = graph.valueDef(work.right);
        if (!leftDef || !rightDef) return false;
        if (!sameOperation(graph, leftDef, rightDef, twoState)) return false;
        const auto leftResults = graph.opResults(leftDef), rightResults = graph.opResults(rightDef);
        if (std::find(leftResults.begin(), leftResults.end(), work.left) - leftResults.begin() !=
            std::find(rightResults.begin(), rightResults.end(), work.right) - rightResults.begin()) return false;
        pending.push_back({work.left, work.right, true});
        const auto leftArgs = graph.opOperands(leftDef), rightArgs = graph.opOperands(rightDef);
        for (std::size_t i = leftArgs.size(); i > 0; --i)
            pending.push_back({leftArgs[i - 1], rightArgs[i - 1]});
    }
    return true;
}

} // namespace

ExprOptPass::ExprOptPass(ExprOptOptions options)
    : Pass("expr-opt", "expr-opt", "GSIM-compatible local expression-tree cleanup"),
      options_(std::move(options))
{}

bool ExprOptPass::supportsDialect(std::string_view dialect) const noexcept
{
    return detail::supports(dialect);
}

PassResult ExprOptPass::run()
{
    PassResult result;
    try {
        auto& graph = [&]() -> Graph& {
            if (options_.top.empty()) {
                if (design().topGraphs().size() != 1) throw std::invalid_argument("Select exactly one top graph with -top");
                return *design().findGraph(design().topGraphs()[0]);
            }
            auto* selected = design().findGraph(options_.top);
            if (!selected) throw std::invalid_argument("Top graph does not exist: " + options_.top);
            return *selected;
        }();
        requireGrhWhole(graph);
        verifyWhole(graph);
        SemanticNodeEvolution evolution(graph, {}, id(), {}, true);
        evolution.begin("local-expression-rewrite");

        const auto beforeOperations = graph.operations().size();
        const auto beforeValues = graph.values().size();
        const auto operations = std::vector<OperationId>(graph.operations().begin(), graph.operations().end());
        std::size_t muxRewrites = 0;
        for (const auto op : operations) {
            if (graph.opKind(op) != OperationKind::kMux) continue;
            const auto args = graph.opOperands(op);
            if (args.size() != 3) continue;
            if (sameValue(graph, args[1], args[2], options_.twoState)) {
                const auto input = args[1];
                constexpr std::string_view reason = "identical_mux_arms";
                detail::recordOperationRewrite(graph, op, reason, graph.opResults(op).front());
                detail::recordOperandSelection(graph, op, 1, reason);
                // Erasing in this order transports the surviving arm's real
                // source boundary from slot 1 to slot 0. Do not union the
                // independent Node identities of the mux or its two arms.
                graph.eraseOperand(op, 2);
                graph.eraseOperand(op, 0);
                detail::rewrite(graph, op, OperationKind::kAssign, std::array{input});
                ++muxRewrites;
            }
        }
        result.changed = muxRewrites != 0 ||
            beforeOperations != graph.operations().size() ||
            beforeValues != graph.values().size();
        verifyWhole(graph);
        evolution.finish();
        const auto summary = "mux-rewrites=" + std::to_string(muxRewrites) +
            " operations=" + std::to_string(beforeOperations) + "->" + std::to_string(graph.operations().size()) +
            " values=" + std::to_string(beforeValues) + "->" + std::to_string(graph.values().size()) +
            " semantic-pruned=0";
        info(summary);
        logInfo(summary);
    } catch (const std::exception& error) {
        this->error(error.what());
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform::grhsim
