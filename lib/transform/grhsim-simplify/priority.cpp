#include "transform/grhsim-simplify/simplify.hpp"

#include "../scalar-logic.hpp"
#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/decode.hpp"
#include "transform/grhsim-simplify/equivalence.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace op = dialect::grh::op;
namespace sim = dialect::grhsim;

constexpr std::size_t kMaxOrKeys = 512;

template <typename Id>
std::size_t idCap(std::span<const Id> ids)
{
    return ids.empty() ? 1 : static_cast<std::size_t>(ids.back().index) + 1;
}

bool isUnsignedBit(const Graph& graph, ValueId v)
{
    return v &&
           graph.valueType(v) == ValueType::Logic &&
           graph.valueDomain(v) == LogicDomain::TwoState &&
           graph.valueShape(v).empty() &&
           graph.valueWidth(v) == 1 &&
           !graph.valueSigned(v);
}

bool isZeroBit(const Graph& graph, ValueId v)
{
    if (!isUnsignedBit(graph, v)) return false;
    const auto lit = detail::scalarLogicLiteral(graph, v, 1);
    return lit && !lit->hasUnknown() && !static_cast<bool>(lit->reductionOr());
}

std::vector<uint8_t> collectFireOps(const Graph& graph)
{
    std::vector<uint8_t> inFire(idCap(graph.operations()), 0);
    std::vector<ValueId> pending;
    for (const auto opId : graph.operations()) {
        const auto kind = graph.opKind(opId);
        const bool isCall = kind == sim::op::systemTask || kind == sim::op::dpicCall;
        if ((sim::isWriter(kind) && kind != sim::op::latchWritePort) || isCall) {
            const auto args = graph.opOperands(opId);
            if (!args.empty()) pending.push_back(args.front());
        }
    }
    std::unordered_set<ValueId, ValueIdHash> visited;
    while (!pending.empty()) {
        const auto v = pending.back();
        pending.pop_back();
        if (!visited.insert(v).second) continue;
        const auto def = graph.valueDef(v);
        if (!def || def.index >= inFire.size()) continue;
        const auto kind = graph.opKind(def);
        if (kind == sim::op::edgeDetect || kind == op::constant) {
            inFire[def.index] = 1;
        } else if (kind == op::bitOr) {
            inFire[def.index] = 1;
            for (const auto arg : graph.opOperands(def)) pending.push_back(arg);
        }
    }
    return inFire;
}

std::vector<OperationId> topologicalOrder(const Graph& graph)
{
    const auto ops = graph.operations();
    std::vector<uint32_t> pending(idCap(ops), 0);
    for (const auto opId : ops) {
        uint32_t count = 0;
        for (const auto arg : graph.opOperands(opId))
            if (graph.valueDef(arg)) ++count;
        pending[opId.index] = count;
    }
    std::vector<OperationId> order;
    order.reserve(ops.size());
    for (const auto opId : ops)
        if (pending[opId.index] == 0) order.push_back(opId);
    for (std::size_t i = 0; i < order.size(); ++i) {
        for (const auto res : graph.opResults(order[i])) {
            for (const auto& user : graph.valueUsers(res)) {
                if (--pending[user.operation.index] == 0)
                    order.push_back(user.operation);
            }
        }
    }
    if (order.size() != ops.size())
        throw std::runtime_error("grhsim-simplify-priority requires an acyclic outer graph");
    return order;
}

struct DecodeHit {
    uint32_t family = 0;
    uint64_t key = 0;
    ValueId canonicalRow{};
    bool valid = false;
};

struct FamilyOrSet {
    uint32_t family = 0;
    std::vector<uint64_t> keys; // sorted, unique
};

ValueId stripBitNot(const Graph& graph, ValueId v)
{
    const auto def = graph.valueDef(v);
    if (!def) return {};
    const auto kind = graph.opKind(def);
    if (kind != op::bitNot && kind != op::logicNot) return {};
    const auto args = graph.opOperands(def);
    if (args.size() != 1 || !isUnsignedBit(graph, args[0])) return {};
    return args[0];
}

} // namespace

bool eliminateExclusivePriorityMasks(Graph& graph, std::size_t threads, bool keepDeclared)
{
    if (graph.metadata(fixedPointBodyMetadata) == AttributeValue(true))
        return false;

    const auto families = partition::readDecodeFamilies(graph);
    if (families.empty()) return false;

    const auto valCap = idCap(graph.values());
    std::vector<DecodeHit> hits(valCap);
    bool anyCertifiedFamily = false;

    for (std::size_t fIdx = 0; fIdx < families.size(); ++fIdx) {
        const auto& family = families[fIdx];
        if (family.rows.size() < 2) continue;
        std::vector<OperationId> cmps;
        cmps.reserve(family.rows.size());
        for (const auto& row : family.rows) cmps.push_back(row.operation);
        // Independent Tier-A mutual-exclusivity certificate check!
        if (!verifyExclusiveDecodeCertificate(graph, {family.input, std::move(cmps)}).proven())
            continue;
        anyCertifiedFamily = true;
        for (const auto& row : family.rows) {
            if (row.result.index < valCap && isUnsignedBit(graph, row.result)) {
                hits[row.result.index] = {static_cast<uint32_t>(fIdx), row.constant, row.result, true};
            }
        }
    }
    if (!anyCertifiedFamily) return false;

    const auto fireOps = collectFireOps(graph);
    const auto order = topologicalOrder(graph);

    // Maps values representing an OR of distinct certified keys from a single family.
    std::unordered_map<uint32_t, FamilyOrSet> orSets;

    auto excludedFromFamily = [&](ValueId cond, uint32_t family, uint64_t targetKey) -> bool {
        if (cond.index < valCap && hits[cond.index].valid) {
            return hits[cond.index].family == family && hits[cond.index].key != targetKey;
        }
        const auto it = orSets.find(cond.index);
        if (it != orSets.end() && it->second.family == family) {
            return !std::ranges::binary_search(it->second.keys, targetKey);
        }
        return false;
    };

    auto getFamilyKeys = [&](ValueId v, uint32_t& outFamily, std::span<const uint64_t>& outKeys,
                             uint64_t& singleBuf) -> bool {
        if (v.index < valCap && hits[v.index].valid) {
            outFamily = hits[v.index].family;
            singleBuf = hits[v.index].key;
            outKeys = std::span<const uint64_t>(&singleBuf, 1);
            return true;
        }
        const auto it = orSets.find(v.index);
        if (it != orSets.end()) {
            outFamily = it->second.family;
            outKeys = it->second.keys;
            return true;
        }
        return false;
    };

    bool changed = false;
    for (const auto opId : order) {
        if (opId.index < fireOps.size() && fireOps[opId.index]) continue;
        const auto results = graph.opResults(opId);
        if (results.size() != 1) continue;
        const auto result = results.front();
        if (result.index >= valCap || !isUnsignedBit(graph, result)) continue;
        if (hits[result.index].valid) continue; // Keep certified decode rows as roots.

        const auto kind = graph.opKind(opId);
        const auto args = graph.opOperands(opId);

        // Propagate through equal-width 1-bit assign copies.
        if (kind == op::assign && args.size() == 1 && isUnsignedBit(graph, args[0])) {
            if (hits[args[0].index].valid) {
                hits[result.index] = hits[args[0].index];
            } else if (const auto it = orSets.find(args[0].index); it != orSets.end()) {
                orSets.emplace(result.index, it->second);
            }
            continue;
        }

        // Track OR-trees of exclusive decode rows from a single family.
        if ((kind == op::bitOr || kind == op::logicOr) && args.size() == 2 &&
            isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
            uint32_t f0 = 0, f1 = 0;
            uint64_t b0 = 0, b1 = 0;
            std::span<const uint64_t> k0, k1;
            if (getFamilyKeys(args[0], f0, k0, b0) && getFamilyKeys(args[1], f1, k1, b1) && f0 == f1 &&
                k0.size() + k1.size() <= kMaxOrKeys) {
                std::vector<uint64_t> merged;
                merged.reserve(k0.size() + k1.size());
                std::ranges::set_union(k0, k1, std::back_inserter(merged));
                if (merged.size() <= kMaxOrKeys)
                    orSets.emplace(result.index, FamilyOrSet{f0, std::move(merged)});
            }
            continue;
        }

        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;

        auto rewriteToRow = [&](const DecodeHit& hit) {
            graph.eraseAttr(opId, partition::decodeFamilyAttr);
            graph.eraseAttr(opId, "grhsim.zeroExtend");
            graph.replaceOperands(opId, std::span(&hit.canonicalRow, 1));
            graph.setOpKind(opId, op::assign);
            hits[result.index] = hit;
            changed = true;
        };

        // Form 1: mux(maskCond, 0, target) or mux(~maskCond, target, 0)
        if (kind == op::mux && args.size() == 3 && isUnsignedBit(graph, args[0]) &&
            isUnsignedBit(graph, args[1]) && isUnsignedBit(graph, args[2])) {
            if (isZeroBit(graph, args[1]) && hits[args[2].index].valid) {
                const auto& target = hits[args[2].index];
                if (excludedFromFamily(args[0], target.family, target.key)) {
                    rewriteToRow(target);
                    continue;
                }
            }
            if (isZeroBit(graph, args[2]) && hits[args[1].index].valid) {
                if (const auto rawMask = stripBitNot(graph, args[0])) {
                    const auto& target = hits[args[1].index];
                    if (excludedFromFamily(rawMask, target.family, target.key)) {
                        rewriteToRow(target);
                        continue;
                    }
                }
            }
            continue;
        }

        // Form 2: bitAnd(target, ~maskCond) or bitAnd(~maskCond, target)
        if ((kind == op::bitAnd || kind == op::logicAnd) && args.size() == 2 &&
            isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
            auto tryAnd = [&](ValueId targetVal, ValueId maskVal) -> bool {
                if (!hits[targetVal.index].valid) return false;
                const auto rawMask = stripBitNot(graph, maskVal);
                if (!rawMask) return false;
                const auto& target = hits[targetVal.index];
                if (!excludedFromFamily(rawMask, target.family, target.key)) return false;
                rewriteToRow(target);
                return true;
            };
            if (tryAnd(args[0], args[1]) || tryAnd(args[1], args[0])) continue;
        }
    }

    if (changed) {
        cheapenGraph(graph, threads, keepDeclared);
        eliminateDeadCode(graph, threads, false, keepDeclared);
        refreshReadAccesses(graph);
        if (graph.metadata(partition::decodeFamilyCountMetadata).has_value())
            partition::annotateDecodeFamilies(graph);
    }
    return changed;
}

namespace {

bool isTwoStateUnsignedScalarP8(const Graph& graph, ValueId v)
{
    return v &&
           graph.valueType(v) == ValueType::Logic &&
           graph.valueDomain(v) == LogicDomain::TwoState &&
           graph.valueShape(v).empty() &&
           graph.valueWidth(v) > 0 &&
           !graph.valueSigned(v);
}

void flattenAndAtomsP8(const Graph& graph, ValueId v, std::vector<ValueId>& out,
                       std::vector<OperationId>& internalOps, uint32_t depth = 0)
{
    if (depth >= 4) {
        out.push_back(v);
        return;
    }
    const auto def = graph.valueDef(v);
    if (def && (graph.opKind(def) == op::bitAnd || graph.opKind(def) == op::logicAnd) &&
        isUnsignedBit(graph, v) && graph.opOperands(def).size() == 2) {
        const auto args = graph.opOperands(def);
        if (isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
            internalOps.push_back(def);
            flattenAndAtomsP8(graph, args[0], out, internalOps, depth + 1);
            flattenAndAtomsP8(graph, args[1], out, internalOps, depth + 1);
            return;
        }
    }
    out.push_back(v);
}

ValueId buildBalancedTreeP8(Graph& graph, OperationKind kind, std::span<const ValueId> inputs,
                            OperationId provenanceAnchor, const std::optional<std::string>& region)
{
    if (inputs.empty()) return {};
    if (inputs.size() == 1) return inputs.front();
    const LogicalType bitType{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    std::vector<ValueId> level(inputs.begin(), inputs.end());
    while (level.size() > 1) {
        std::vector<ValueId> next;
        next.reserve((level.size() + 1) / 2);
        for (std::size_t i = 0; i < level.size(); i += 2) {
            if (i + 1 == level.size()) {
                next.push_back(level[i]);
                continue;
            }
            const auto newOp = graph.createTemporaryOperation(kind);
            const auto newVal = graph.createTemporaryValue(bitType);
            graph.addOperand(newOp, level[i]);
            graph.addOperand(newOp, level[i + 1]);
            graph.addResult(newOp, newVal);
            if (region) graph.setAttr(newOp, regionAttr, *region);
            core::detail::mergeFirrtlProvenance(graph, newOp, provenanceAnchor);
            next.push_back(newVal);
        }
        level = std::move(next);
    }
    return level.front();
}

} // namespace

bool factorPredicateRectangles(Graph& graph, std::size_t threads, bool keepDeclared,
                               const P8FactorOptions& options)
{
    const auto fireOps = collectFireOps(graph);
    const auto ops = graph.operations();
    const auto allValues = graph.values();
    std::vector<uint8_t> protectedVal(idCap(allValues), 0);
    for (const auto v : allValues) {
        const auto def = graph.valueDef(v);
        protectedVal[v.index] = graph.valueIsInput(v) || graph.valueIsOutput(v) || graph.valueIsInout(v) ||
            (keepDeclared && (graph.isDeclaredSymbol(graph.valueSymbol(v)) ||
                              (def && graph.isDeclaredSymbol(graph.operationSymbol(def)))));
    }

    struct TermInfo {
        ValueId leaf{};
        std::vector<ValueId> atoms; // sorted unique
        std::vector<OperationId> internalAndOps;
    };

    bool changed = false;
    // Snapshot initial ops because we append newly created ops during materialization.
    std::vector<OperationId> candidates(ops.begin(), ops.end());
    for (const auto rootOp : candidates) {
        if (rootOp.index < fireOps.size() && fireOps[rootOp.index])
            continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(rootOp)))
            continue;
        if (graph.opKind(rootOp) != op::reduceOr)
            continue;
        const auto rootArgs = graph.opOperands(rootOp);
        const auto rootResList = graph.opResults(rootOp);
        if (rootArgs.size() != 1 || rootResList.size() != 1)
            continue;
        const auto rootRes = rootResList.front();
        if (!isUnsignedBit(graph, rootRes))
            continue;

        const auto srcVal = rootArgs.front();
        if (!isTwoStateUnsignedScalarP8(graph, srcVal))
            continue;
        const auto srcW = graph.valueWidth(srcVal);
        if (srcW < static_cast<int32_t>(options.minProducts) ||
            srcW > static_cast<int32_t>(options.maxProducts))
            continue;

        // Flatten private single-use concat tree feeding rootOp.
        std::vector<ValueId> leaves;
        std::vector<OperationId> concatOps;
        leaves.reserve(static_cast<std::size_t>(srcW));
        auto flattenConcat = [&](auto&& self, ValueId v, OperationId expectedUser, uint32_t depth) -> bool {
            if (depth > 16 || !v || !isTwoStateUnsignedScalarP8(graph, v)) return false;
            if (v.index < protectedVal.size() && protectedVal[v.index]) return false;
            const auto users = graph.valueUsers(v);
            if (users.size() != 1 || users.front().operation != expectedUser) return false;
            const auto def = graph.valueDef(v);
            if (!def || graph.opKind(def) != op::concat) return false;
            if (def.index < fireOps.size() && fireOps[def.index]) return false;
            concatOps.push_back(def);
            for (const auto a : graph.opOperands(def)) {
                if (isUnsignedBit(graph, a)) {
                    if (leaves.size() >= options.maxProducts) return false;
                    leaves.push_back(a);
                } else if (isTwoStateUnsignedScalarP8(graph, a) && graph.valueWidth(a) > 1) {
                    if (!self(self, a, def, depth + 1)) return false;
                } else {
                    return false;
                }
            }
            return true;
        };
        if (!flattenConcat(flattenConcat, srcVal, rootOp, 0))
            continue;
        if (leaves.size() < options.minProducts || leaves.size() > options.maxProducts)
            continue;

        // Deduplicate leaves & decompose 2..4-atom AND product terms.
        std::vector<TermInfo> products;
        std::vector<ValueId> baseResiduals;
        std::unordered_set<uint32_t> seenLeaf;
        seenLeaf.reserve(leaves.size());
        for (const auto leaf : leaves) {
            if (!seenLeaf.insert(leaf.index).second) continue;
            TermInfo ti;
            ti.leaf = leaf;
            flattenAndAtomsP8(graph, leaf, ti.atoms, ti.internalAndOps);
            std::sort(ti.atoms.begin(), ti.atoms.end(), [](ValueId a, ValueId b) { return a.index < b.index; });
            ti.atoms.erase(std::unique(ti.atoms.begin(), ti.atoms.end()), ti.atoms.end());
            if (ti.atoms.size() >= 2 && ti.atoms.size() <= 4) {
                products.push_back(std::move(ti));
            } else {
                baseResiduals.push_back(leaf);
            }
        }
        if (products.size() < options.minProducts)
            continue;

        // Count atom frequencies across candidate products.
        std::unordered_map<uint32_t, std::size_t> atomFreq;
        atomFreq.reserve(products.size() * 2);
        for (const auto& ti : products)
            for (const auto a : ti.atoms) ++atomFreq[a.index];

        // Split each product into (primaryPred = lowest-frequency atom, qualAtoms = remaining sorted atoms).
        struct Edge {
            ValueId pred{};
            std::size_t qualId = 0;
            std::size_t prodIdx = 0;
        };
        std::vector<std::vector<ValueId>> qualTable;
        std::map<std::vector<uint32_t>, std::size_t> qualIntern;
        std::vector<Edge> edges;
        edges.reserve(products.size());

        for (std::size_t pi = 0; pi < products.size(); ++pi) {
            const auto& atoms = products[pi].atoms;
            std::size_t bestIdx = 0;
            for (std::size_t i = 1; i < atoms.size(); ++i) {
                const auto fCur = atomFreq[atoms[i].index];
                const auto fBest = atomFreq[atoms[bestIdx].index];
                if (fCur < fBest || (fCur == fBest && atoms[i].index < atoms[bestIdx].index))
                    bestIdx = i;
            }
            const ValueId pred = atoms[bestIdx];
            std::vector<ValueId> qual;
            std::vector<uint32_t> qKey;
            qual.reserve(atoms.size() - 1);
            qKey.reserve(atoms.size() - 1);
            for (std::size_t i = 0; i < atoms.size(); ++i) {
                if (i == bestIdx) continue;
                qual.push_back(atoms[i]);
                qKey.push_back(atoms[i].index);
            }
            auto [it, inserted] = qualIntern.emplace(std::move(qKey), qualTable.size());
            if (inserted) qualTable.push_back(std::move(qual));
            edges.push_back({pred, it->second, pi});
        }
        if (qualTable.size() > 128)
            continue;

        // Build both orientations (0: group preds by identical N(p); 1: group quals by identical N(q))
        // and select the strictly cheaper valid factorization.
        struct Plan {
            bool valid = false;
            std::vector<PredicateRectangleClass> classes;
            std::vector<ValueId> residuals;
            std::vector<std::size_t> factoredProdIndices;
            std::size_t newOps = 0;
        };

        auto evaluateOrientation = [&](bool transpose) -> Plan {
            Plan plan;
            plan.residuals = baseResiduals;
            if (!transpose) {
                // Map pred -> sorted unique qualIds (and track prodIndices)
                std::map<uint32_t, std::pair<ValueId, std::vector<std::pair<std::size_t, std::size_t>>>> predAdj;
                for (const auto& e : edges) {
                    auto& slot = predAdj[e.pred.index];
                    slot.first = e.pred;
                    slot.second.emplace_back(e.qualId, e.prodIdx);
                }
                // Group preds by exact sorted qualId set
                std::map<std::vector<std::size_t>, std::vector<std::pair<ValueId, std::vector<std::size_t>>>> groups;
                for (auto& [pIdx, val] : predAdj) {
                    auto& adj = val.second;
                    std::sort(adj.begin(), adj.end());
                    std::vector<std::size_t> qSet;
                    std::vector<std::size_t> pIndices;
                    for (const auto& [qid, prodIdx] : adj) {
                        if (qSet.empty() || qSet.back() != qid) qSet.push_back(qid);
                        pIndices.push_back(prodIdx);
                    }
                    if (qSet.size() > 16) {
                        for (const auto prodIdx : pIndices) plan.residuals.push_back(products[prodIdx].leaf);
                        continue;
                    }
                    groups[std::move(qSet)].emplace_back(val.first, std::move(pIndices));
                }
                std::unordered_set<std::size_t> usedQuals;
                for (const auto& [qSet, members] : groups) {
                    if (qSet.size() == 1 && members.size() == 1) {
                        for (const auto prodIdx : members.front().second)
                            plan.residuals.push_back(products[prodIdx].leaf);
                        continue;
                    }
                    PredicateRectangleClass cls;
                    for (const auto& [predVal, pIndices] : members) {
                        cls.predicates.push_back(predVal);
                        for (const auto prodIdx : pIndices) plan.factoredProdIndices.push_back(prodIdx);
                    }
                    for (const auto qid : qSet) {
                        cls.qualifiers.push_back(qualTable[qid]);
                        usedQuals.insert(qid);
                    }
                    plan.classes.push_back(std::move(cls));
                }
                if (plan.classes.empty()) return plan;
                std::size_t cost = 0;
                for (const auto qid : usedQuals)
                    cost += qualTable[qid].size() > 1 ? qualTable[qid].size() - 1 : 0;
                for (const auto& cls : plan.classes) {
                    cost += (cls.predicates.size() - 1);
                    cost += (cls.qualifiers.size() - 1);
                    cost += 1; // AND of pred-OR and qual-OR
                }
                const std::size_t topTerms = plan.classes.size() + plan.residuals.size();
                if (topTerms > 1) cost += (topTerms - 1);
                plan.newOps = cost;
                plan.valid = true;
            } else {
                // Transpose: group quals by exact sorted pred set
                std::map<std::size_t, std::vector<std::pair<uint32_t, std::pair<ValueId, std::size_t>>>> qualAdj;
                for (const auto& e : edges)
                    qualAdj[e.qualId].push_back({e.pred.index, {e.pred, e.prodIdx}});
                std::map<std::vector<uint32_t>, std::pair<std::vector<ValueId>, std::vector<std::pair<std::size_t, std::vector<std::size_t>>>>> groups;
                for (auto& [qid, adj] : qualAdj) {
                    std::sort(adj.begin(), adj.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
                    std::vector<uint32_t> pKeys;
                    std::vector<ValueId> pVals;
                    std::vector<std::size_t> pIndices;
                    for (const auto& [pk, pv] : adj) {
                        if (pKeys.empty() || pKeys.back() != pk) {
                            pKeys.push_back(pk);
                            pVals.push_back(pv.first);
                        }
                        pIndices.push_back(pv.second);
                    }
                    auto& slot = groups[pKeys];
                    if (slot.first.empty()) slot.first = std::move(pVals);
                    slot.second.emplace_back(qid, std::move(pIndices));
                }
                std::unordered_set<std::size_t> usedQuals;
                for (const auto& [pKeys, g] : groups) {
                    if (pKeys.size() == 1 && g.second.size() == 1) {
                        for (const auto prodIdx : g.second.front().second)
                            plan.residuals.push_back(products[prodIdx].leaf);
                        continue;
                    }
                    PredicateRectangleClass cls;
                    cls.predicates = g.first;
                    for (const auto& [qid, pIndices] : g.second) {
                        cls.qualifiers.push_back(qualTable[qid]);
                        usedQuals.insert(qid);
                        for (const auto prodIdx : pIndices) plan.factoredProdIndices.push_back(prodIdx);
                    }
                    plan.classes.push_back(std::move(cls));
                }
                if (plan.classes.empty()) return plan;
                std::size_t cost = 0;
                for (const auto qid : usedQuals)
                    cost += qualTable[qid].size() > 1 ? qualTable[qid].size() - 1 : 0;
                for (const auto& cls : plan.classes) {
                    cost += (cls.predicates.size() - 1);
                    cost += (cls.qualifiers.size() - 1);
                    cost += 1;
                }
                const std::size_t topTerms = plan.classes.size() + plan.residuals.size();
                if (topTerms > 1) cost += (topTerms - 1);
                plan.newOps = cost;
                plan.valid = true;
            }
            return plan;
        };

        Plan p0 = evaluateOrientation(false);
        Plan p1 = evaluateOrientation(true);
        Plan best = (!p0.valid) ? std::move(p1)
                  : (!p1.valid) ? std::move(p0)
                  : (p0.newOps <= p1.newOps ? std::move(p0) : std::move(p1));
        if (!best.valid || best.classes.empty())
            continue;

        // Compute exact removable original private ops (concatOps + rootOp + private internal AND ops).
        std::unordered_set<OperationId, OperationIdHash> removableOps;
        removableOps.insert(rootOp);
        for (const auto cop : concatOps) removableOps.insert(cop);
        for (const auto prodIdx : best.factoredProdIndices) {
            for (const auto aop : products[prodIdx].internalAndOps) {
                if (aop.index < fireOps.size() && fireOps[aop.index]) continue;
                const auto rList = graph.opResults(aop);
                if (rList.size() == 1 && rList.front().index < protectedVal.size() &&
                    protectedVal[rList.front().index])
                    continue;
                removableOps.insert(aop);
            }
        }
        // Iteratively prune any op from removableOps that has a user outside removableOps.
        bool pruned = true;
        while (pruned) {
            pruned = false;
            for (auto it = removableOps.begin(); it != removableOps.end();) {
                const OperationId opId = *it;
                if (opId == rootOp) { ++it; continue; }
                bool escapes = false;
                for (const auto res : graph.opResults(opId)) {
                    for (const auto& u : graph.valueUsers(res)) {
                        if (!removableOps.contains(u.operation)) {
                            escapes = true;
                            break;
                        }
                    }
                    if (escapes) break;
                }
                if (escapes) {
                    it = removableOps.erase(it);
                    pruned = true;
                } else {
                    ++it;
                }
            }
        }
        const std::size_t origPrivateOps = removableOps.size();
        if (origPrivateOps <= best.newOps)
            continue;
        const std::size_t netRemoved = origPrivateOps - best.newOps;
        if (netRemoved < options.minNetRemoved ||
            netRemoved * 100 < origPrivateOps * options.minSavingPercent)
            continue;

        // Fail-closed independent Cartesian-product equivalence verification!
        PredicateRectangleCertificate cert{rootRes, best.classes, best.residuals};
        if (!verifyPredicateRectangleCertificate(graph, cert).proven())
            continue;

        // Preserve uniform regionAttr if present on rootOp.
        const auto region = readAttribute<std::string>(graph, rootOp, regionAttr);

        // Materialize shared qualifier conjunctions once per lane.
        std::map<std::vector<uint32_t>, ValueId> materializedQual;
        auto getQualValue = [&](const std::vector<ValueId>& qAtoms) -> ValueId {
            if (qAtoms.size() == 1) return qAtoms.front();
            std::vector<uint32_t> key;
            key.reserve(qAtoms.size());
            for (const auto a : qAtoms) key.push_back(a.index);
            if (const auto it = materializedQual.find(key); it != materializedQual.end())
                return it->second;
            const ValueId v = buildBalancedTreeP8(graph, op::bitAnd, qAtoms, rootOp, region);
            materializedQual.emplace(std::move(key), v);
            return v;
        };

        std::vector<ValueId> topOrTerms;
        topOrTerms.reserve(best.classes.size() + best.residuals.size());
        const LogicalType bitType{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
        for (const auto& cls : best.classes) {
            const ValueId predOr = buildBalancedTreeP8(graph, op::bitOr, cls.predicates, rootOp, region);
            std::vector<ValueId> qVals;
            qVals.reserve(cls.qualifiers.size());
            for (const auto& qAtoms : cls.qualifiers)
                qVals.push_back(getQualValue(qAtoms));
            const ValueId qualOr = buildBalancedTreeP8(graph, op::bitOr, qVals, rootOp, region);
            const auto andOp = graph.createTemporaryOperation(op::bitAnd);
            const auto andVal = graph.createTemporaryValue(bitType);
            graph.addOperand(andOp, predOr);
            graph.addOperand(andOp, qualOr);
            graph.addResult(andOp, andVal);
            if (region) graph.setAttr(andOp, regionAttr, *region);
            core::detail::mergeFirrtlProvenance(graph, andOp, rootOp);
            topOrTerms.push_back(andVal);
        }
        for (const auto r : best.residuals)
            topOrTerms.push_back(r);

        const ValueId finalVal = buildBalancedTreeP8(graph, op::bitOr, topOrTerms, rootOp, region);
        graph.eraseAttr(rootOp, partition::decodeFamilyAttr);
        graph.eraseAttr(rootOp, "grhsim.zeroExtend");
        graph.replaceOperands(rootOp, std::span(&finalVal, 1));
        graph.setOpKind(rootOp, op::assign);
        changed = true;
    }

    if (changed) {
        cheapenGraph(graph, threads, keepDeclared);
        eliminateDeadCode(graph, threads, false, keepDeclared);
        refreshReadAccesses(graph);
        if (graph.metadata(partition::decodeFamilyCountMetadata).has_value())
            partition::annotateDecodeFamilies(graph);
    }
    return changed;
}

} // namespace wolvrix::lib::transform::simplify
