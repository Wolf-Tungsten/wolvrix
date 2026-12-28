#include "transform/grhsim-simplify/simplify.hpp"

#include "../scalar-logic.hpp"
#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/decode.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace op = dialect::grh::op;
namespace sim = dialect::grhsim;

constexpr int32_t kMaxConstWidth = 4096;
constexpr std::size_t kMaxAndLeaves = 64;
constexpr std::size_t kMaxOrLeaves = 1024;
constexpr std::size_t kMaxCubesPerWord = 256;
constexpr uint32_t kMaxTreeDepth = 48;

template <typename Id>
std::size_t idCap(std::span<const Id> ids)
{
    return ids.empty() ? 1 : static_cast<std::size_t>(ids.back().index) + 1;
}

uint64_t widthMask64(int32_t width)
{
    if (width <= 0) return 0;
    if (width >= 64) return ~uint64_t{0};
    return (uint64_t{1} << width) - 1;
}

bool semanticAttr(std::string_view key)
{
    return key != sourceAttr && key != regionAttr && key != partition::decodeFamilyAttr &&
           !core::detail::isFirrtlProvenanceKey(key);
}

bool hasSemanticAttrs(const Graph& graph, OperationId opId)
{
    for (const auto attr : graph.opAttrRange(opId))
        if (semanticAttr(attr.key())) return true;
    return false;
}

bool isTwoStateScalar(const Graph& graph, ValueId v)
{
    return v &&
           graph.valueType(v) == ValueType::Logic &&
           graph.valueDomain(v) == LogicDomain::TwoState &&
           graph.valueShape(v).empty() &&
           graph.valueWidth(v) > 0;
}

bool isUnsignedBit(const Graph& graph, ValueId v)
{
    return isTwoStateScalar(graph, v) && graph.valueWidth(v) == 1 && !graph.valueSigned(v);
}

std::optional<slang::SVInt> getLiteral(const Graph& graph, ValueId v, int32_t maxWidth = kMaxConstWidth)
{
    ValueId views[16];
    std::size_t depth = 0;
    while (v && isTwoStateScalar(graph, v) && graph.valueWidth(v) <= maxWidth) {
        if (auto bits = detail::scalarLogicLiteral(graph, v, maxWidth)) {
            if (bits->hasUnknown()) return {};
            while (depth) {
                bits->setSigned(graph.valueSigned(v));
                v = views[--depth];
                *bits = bits->resize(graph.valueWidth(v));
                bits->setSigned(graph.valueSigned(v));
            }
            return bits;
        }
        const auto def = graph.valueDef(v);
        if (!def || graph.opKind(def) != op::assign || depth == std::size(views) ||
            graph.opOperands(def).size() != 1)
            break;
        const ValueId src = graph.opOperands(def).front();
        if (!isTwoStateScalar(graph, src)) break;
        const bool sameW = (graph.valueWidth(src) == graph.valueWidth(v));
        const bool isZExt = (readAttribute<bool>(graph, def, "grhsim.zeroExtend") == true) &&
                            !graph.valueSigned(src) && !graph.valueSigned(v) &&
                            graph.valueWidth(src) < graph.valueWidth(v);
        if (!sameW && !isZExt) break;
        views[depth++] = v;
        v = src;
    }
    return {};
}

bool isZeroLit(const std::optional<slang::SVInt>& bits)
{
    return bits && !bits->hasUnknown() && !static_cast<bool>(bits->reductionOr());
}

bool isAllOnesLit(const std::optional<slang::SVInt>& bits)
{
    return bits && !bits->hasUnknown() && static_cast<bool>(bits->reductionAnd());
}

std::string formatHexConst(int32_t width, uint64_t value)
{
    std::ostringstream os;
    os << width << "'h" << std::hex << (value & widthMask64(width));
    return os.str();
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
        throw std::runtime_error("grhsim-simplify-wordmatch requires an acyclic outer graph");
    return order;
}

ValueId stripCopy(const Graph& graph, ValueId v)
{
    uint32_t steps = 0;
    while (v && steps++ < 16) {
        const auto def = graph.valueDef(v);
        if (!def) break;
        const auto kind = graph.opKind(def);
        const auto args = graph.opOperands(def);
        if (kind == op::assign && args.size() == 1 && graph.sameValueType(args[0], v)) {
            v = args[0];
            continue;
        }
        if (kind == op::sliceStatic && args.size() == 1 && graph.sameValueType(args[0], v)) {
            const auto start = readAttribute<int64_t>(graph, def, "sliceStart");
            const auto end = readAttribute<int64_t>(graph, def, "sliceEnd");
            if (start && end && *start == 0 && *end == graph.valueWidth(v) - 1) {
                v = args[0];
                continue;
            }
        }
        break;
    }
    return v;
}

// Match an equality/inequality against a <=64-bit constant, accounting for
// SystemVerilog width/signedness extension rules (matching decode.cpp).
enum class ConstCompareStatus : uint8_t {
    NotConst,
    AlwaysFalse,
    AlwaysTrue,
    ExactValue
};

struct ConstCompareMatch {
    ConstCompareStatus status = ConstCompareStatus::NotConst;
    ValueId lhs{};
    uint64_t constant = 0;
    bool isNe = false;
};

ConstCompareMatch matchScalarConstCompare(const Graph& graph, OperationId opId)
{
    const auto kind = graph.opKind(opId);
    if (kind != op::eq && kind != op::ne) return {};
    const auto args = graph.opOperands(opId);
    if (args.size() != 2) return {};
    const auto isConstDef = [&](ValueId v) {
        const auto d = graph.valueDef(v);
        return d && graph.opKind(d) == op::constant;
    };
    const bool c0 = isConstDef(args[0]);
    const bool c1 = isConstDef(args[1]);
    if (c0 == c1) return {};
    const ValueId lhs = c0 ? args[1] : args[0];
    const ValueId litVal = c0 ? args[0] : args[1];
    if (!isTwoStateScalar(graph, lhs) || !isTwoStateScalar(graph, litVal)) return {};
    const int32_t wL = graph.valueWidth(lhs);
    const int32_t wK = graph.valueWidth(litVal);
    if (wL > 64 || wK > 64) return {};
    auto bits = getLiteral(graph, litVal, 64);
    if (!bits || bits->hasUnknown()) return {};
    const bool sign = graph.valueSigned(lhs) && graph.valueSigned(litVal);
    const int32_t cmpW = std::max(wL, wK);
    bits->setSigned(sign);
    auto ext = bits->resize(cmpW);
    ext.setSigned(false);
    const uint64_t raw = ext.as<uint64_t>().value();
    const uint64_t lowMask = widthMask64(wL);
    const uint64_t c = raw & lowMask;
    const bool neg = sign && ((c & (uint64_t{1} << (wL - 1))) != 0);
    const uint64_t restored = neg ? (c | (widthMask64(cmpW) & ~lowMask)) : c;
    const bool isNe = (kind == op::ne);
    if (restored != raw)
        return {isNe ? ConstCompareStatus::AlwaysTrue : ConstCompareStatus::AlwaysFalse, lhs, 0, isNe};
    return {ConstCompareStatus::ExactValue, lhs, c, isNe};
}

// Predicate: (!negated) => ((word & mask) == pattern),
//            (negated)  => ((word & mask) != pattern).
// Invariants: word is <=64b two-state scalar logic, mask != 0, (pattern & ~mask) == 0.
struct WordPred {
    ValueId word{};
    uint64_t mask = 0;
    uint64_t pattern = 0;
    bool negated = false;
    bool valid = false;

    bool operator==(const WordPred&) const = default;
};

constexpr uint32_t kSharedRegion = 0x7fffffffU;

// Assign each operation a single-sink MFFC region ID (reverse topological order).
// Operations whose users all belong to the exact same sink cone get that sink's
// region ID (> 0, != kSharedRegion). Operations with users in multiple sinks
// (or zero users) receive kSharedRegion.
std::vector<uint32_t> computeRegionIds(const Graph& graph, const std::vector<OperationId>& order)
{
    const auto ops = graph.operations();
    std::vector<uint32_t> region(idCap(ops), 0);

    std::unordered_set<uint32_t> extOutputs;
    for (const auto& port : graph.outputPorts())
        extOutputs.insert(port.value.index);
    for (const auto& port : graph.inoutPorts()) {
        extOutputs.insert(port.out.index);
        extOutputs.insert(port.oe.index);
    }
    for (const auto v : externalPortValues(graph))
        extOutputs.insert(v.index);

    uint32_t nextSinkId = 1;
    for (const auto opId : order) {
        const auto kind = graph.opKind(opId);
        bool isSink = sim::isWriter(kind) || kind == sim::op::dpicCall ||
                      kind == sim::op::systemTask || kind == fixedPoint ||
                      kind == sim::op::edgeDetect;
        if (!isSink) {
            for (const auto res : graph.opResults(opId)) {
                if (extOutputs.contains(res.index)) {
                    isSink = true;
                    break;
                }
            }
        }
        if (isSink)
            region[opId.index] = nextSinkId++;
    }

    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        const auto opId = *it;
        if (region[opId.index] != 0) continue;
        uint32_t uniqueReg = 0;
        bool multi = false;
        for (const auto res : graph.opResults(opId)) {
            for (const auto& user : graph.valueUsers(res)) {
                const uint32_t ur = (user.operation.index < region.size()) ? region[user.operation.index] : kSharedRegion;
                if (ur == 0 || ur == kSharedRegion) {
                    multi = true;
                    break;
                }
                if (uniqueReg == 0) uniqueReg = ur;
                else if (uniqueReg != ur) {
                    multi = true;
                    break;
                }
            }
            if (multi) break;
        }
        region[opId.index] = (multi || uniqueReg == 0) ? kSharedRegion : uniqueReg;
    }

    return region;
}

std::size_t deadLeafOpCost(const Graph& graph, ValueId leaf, bool parentKilled)
{
    if (!parentKilled || graph.valueUsers(leaf).size() != 1) return 0;
    const auto def = graph.valueDef(leaf);
    if (!def) return 0;
    const auto k = graph.opKind(def);
    const auto args = graph.opOperands(def);
    if ((k == op::eq || k == op::ne) && args.size() == 2) {
        for (const auto a : args) {
            const auto ad = graph.valueDef(a);
            if (ad && graph.opKind(ad) != op::constant && graph.valueUsers(a).size() == 1) {
                const auto ak = graph.opKind(ad);
                if (ak == op::bitAnd || ak == op::sliceStatic)
                    return 2;
            }
        }
        return 1;
    }
    if ((k == op::bitNot || k == op::logicNot) && args.size() == 1) {
        const auto ad = graph.valueDef(args[0]);
        if (ad && graph.opKind(ad) == op::sliceStatic && graph.valueUsers(args[0]).size() == 1)
            return 2;
        return 1;
    }
    return 1;
}

struct MaskKey {
    uint32_t region = 0;
    uint32_t wordIdx = 0;
    uint64_t mask = 0;
    bool operator==(const MaskKey&) const = default;
};

struct MaskKeyHash {
    std::size_t operator()(const MaskKey& k) const noexcept
    {
        return (static_cast<std::size_t>(k.region) * 0x94d049bb133111ebULL) ^
               (static_cast<std::size_t>(k.wordIdx) * 0x9e3779b97f4a7c15ULL) ^
               (static_cast<std::size_t>(k.mask) * 0xbf58476d1ce4e5b9ULL);
    }
};

struct EqKey {
    uint32_t region = 0;
    uint32_t wordIdx = 0;
    uint64_t mask = 0;
    uint64_t pattern = 0;
    bool negated = false;
    bool operator==(const EqKey&) const = default;
};

struct EqKeyHash {
    std::size_t operator()(const EqKey& k) const noexcept
    {
        std::size_t h = static_cast<std::size_t>(k.region) * 0x517cc1b727220a95ULL;
        h ^= static_cast<std::size_t>(k.wordIdx) * 0x9e3779b97f4a7c15ULL;
        h ^= static_cast<std::size_t>(k.mask) * 0xbf58476d1ce4e5b9ULL;
        h ^= static_cast<std::size_t>(k.pattern) * 0x94d049bb133111ebULL;
        h ^= k.negated ? 0x5555555555555555ULL : 0ULL;
        return h;
    }
};

struct ConstKey {
    int32_t width = 1;
    bool isSigned = false;
    uint64_t value = 0;
    bool operator==(const ConstKey&) const = default;
};

struct ConstKeyHash {
    std::size_t operator()(const ConstKey& k) const noexcept
    {
        return (static_cast<std::size_t>(k.width) << 33) ^
               (static_cast<std::size_t>(k.isSigned) << 32) ^
               static_cast<std::size_t>(k.value * 0x9e3779b97f4a7c15ULL);
    }
};

struct SliceBitKey {
    uint32_t region = 0;
    uint32_t wordIdx = 0;
    int32_t bit = 0;
    bool operator==(const SliceBitKey&) const = default;
};

struct SliceBitKeyHash {
    std::size_t operator()(const SliceBitKey& k) const noexcept
    {
        return (static_cast<std::size_t>(k.region) * 0x94d049bb133111ebULL) ^
               (static_cast<std::size_t>(k.wordIdx) << 8) ^ static_cast<std::size_t>(k.bit);
    }
};

struct NotKey {
    uint32_t region = 0;
    uint32_t valIdx = 0;
    bool operator==(const NotKey&) const = default;
};

struct NotKeyHash {
    std::size_t operator()(const NotKey& k) const noexcept
    {
        return (static_cast<std::size_t>(k.region) * 0x94d049bb133111ebULL) ^
               (static_cast<std::size_t>(k.valIdx) * 0x9e3779b97f4a7c15ULL);
    }
};

struct BinOpKey {
    uint32_t region = 0;
    uint32_t kind = 0;
    uint32_t a = 0;
    uint32_t b = 0;
    bool operator==(const BinOpKey&) const = default;
};

struct BinOpKeyHash {
    std::size_t operator()(const BinOpKey& k) const noexcept
    {
        return (static_cast<std::size_t>(k.region) * 0x517cc1b727220a95ULL) ^
               (static_cast<std::size_t>(k.kind) * 0x9e3779b97f4a7c15ULL) ^
               (static_cast<std::size_t>(k.a) * 0xbf58476d1ce4e5b9ULL) ^
               (static_cast<std::size_t>(k.b) * 0x94d049bb133111ebULL);
    }
};

struct Emitter {
    Graph& graph;
    WordMatchSharing sharing;
    std::vector<uint32_t> opRegion;
    std::unordered_map<ConstKey, ValueId, ConstKeyHash> constCache;
    std::unordered_map<MaskKey, ValueId, MaskKeyHash> maskCache;
    std::unordered_map<EqKey, ValueId, EqKeyHash> predCache;
    std::unordered_map<SliceBitKey, ValueId, SliceBitKeyHash> sliceBitCache;
    std::unordered_map<NotKey, ValueId, NotKeyHash> notCache;
    std::unordered_map<BinOpKey, ValueId, BinOpKeyHash> binOpCache;

    Emitter(Graph& g, WordMatchSharing s, std::vector<uint32_t> regions)
        : graph(g), sharing(s), opRegion(std::move(regions))
    {
        if (sharing == WordMatchSharing::Private) return;
        // Pre-populate caches with existing masked words, slices, and comparisons
        // scoped by region (global=0 in Global mode; single-sink regionId in Region mode)
        // so emitted rewrites reuse existing in-region IR ops without crossing cone boundaries!
        for (const auto opId : graph.operations()) {
            uint32_t reg = 0;
            if (sharing == WordMatchSharing::Region) {
                reg = (opId.index < opRegion.size()) ? opRegion[opId.index] : kSharedRegion;
                if (reg == 0 || reg == kSharedRegion) continue;
            }
            const auto results = graph.opResults(opId);
            if (results.size() != 1) continue;
            const auto res = results.front();
            if (!isTwoStateScalar(graph, res)) continue;
            const auto kind = graph.opKind(opId);
            const auto args = graph.opOperands(opId);
            if (kind == op::bitAnd && args.size() == 2 && graph.valueWidth(res) <= 64) {
                for (int side = 0; side < 2; ++side) {
                    const auto src = stripCopy(graph, args[side]);
                    const auto kVal = args[1 - side];
                    if (isTwoStateScalar(graph, src) && graph.sameValueType(src, res) &&
                        graph.valueDef(kVal) && graph.opKind(graph.valueDef(kVal)) == op::constant) {
                        if (const auto lit = getLiteral(graph, kVal, 64); lit && !lit->hasUnknown()) {
                            const uint64_t m = lit->as<uint64_t>().value() & widthMask64(graph.valueWidth(src));
                            maskCache.emplace(MaskKey{reg, src.index, m}, res);
                        }
                    }
                }
            } else if (kind == op::sliceStatic && args.size() == 1 && isUnsignedBit(graph, res)) {
                const auto src = stripCopy(graph, args[0]);
                const auto st = readAttribute<int64_t>(graph, opId, "sliceStart");
                const auto en = readAttribute<int64_t>(graph, opId, "sliceEnd");
                if (st && en && *st == *en && *st >= 0 && *st < 64 &&
                    isTwoStateScalar(graph, src) && graph.valueWidth(src) <= 64) {
                    sliceBitCache.emplace(SliceBitKey{reg, src.index, static_cast<int32_t>(*st)}, res);
                }
            } else if ((kind == op::bitNot || kind == op::logicNot) && args.size() == 1 &&
                       isUnsignedBit(graph, res) && isUnsignedBit(graph, args[0])) {
                notCache.emplace(NotKey{reg, stripCopy(graph, args[0]).index}, res);
            } else if ((kind == op::bitAnd || kind == op::bitOr) && args.size() == 2 &&
                       isUnsignedBit(graph, res) && isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
                const uint32_t ia = stripCopy(graph, args[0]).index;
                const uint32_t ib = stripCopy(graph, args[1]).index;
                binOpCache.emplace(BinOpKey{reg, static_cast<uint32_t>(kind), std::min(ia, ib), std::max(ia, ib)}, res);
            }
        }
    }

    void updateRegions(std::vector<uint32_t> regions)
    {
        opRegion = std::move(regions);
    }

    uint32_t cacheRegionFor(OperationId opId) const
    {
        if (sharing == WordMatchSharing::Global) return 0;
        if (sharing == WordMatchSharing::Private) return (1U << 31) | opId.index;
        const uint32_t r = (opId.index < opRegion.size()) ? opRegion[opId.index] : kSharedRegion;
        if (r != 0 && r != kSharedRegion) return r;
        return (1U << 31) | opId.index;
    }

    void tagRegion(OperationId opId, uint32_t cacheRegion)
    {
        if (sharing != WordMatchSharing::Global)
            graph.setAttr(opId, regionAttr, static_cast<int64_t>(cacheRegion));
    }

    std::size_t predOpCost(const WordPred& pred, uint32_t cacheRegion) const
    {
        const int32_t w = graph.valueWidth(pred.word);
        const uint64_t full = widthMask64(w);
        const uint64_t mask = pred.mask & full;
        const uint64_t pat = pred.pattern & mask;
        if (mask == 0) return 0;
        if (std::has_single_bit(mask)) {
            const int32_t bit = std::countr_zero(mask);
            const bool wantOne = ((pat != 0) != pred.negated);
            const auto sit = sliceBitCache.find(SliceBitKey{cacheRegion, pred.word.index, bit});
            if (sit == sliceBitCache.end())
                return wantOne ? 1 : 2;
            if (wantOne) return 0;
            return notCache.contains(NotKey{cacheRegion, stripCopy(graph, sit->second).index}) ? 0 : 1;
        }
        if (predCache.contains(EqKey{cacheRegion, pred.word.index, mask, pat, pred.negated}))
            return 0;
        if (mask == full || maskCache.contains(MaskKey{cacheRegion, pred.word.index, mask}))
            return 1;
        return 2;
    }

    ValueId getConst(int32_t width, uint64_t value, bool isSigned = false)
    {
        const uint64_t masked = value & widthMask64(width);
        const ConstKey key{width, isSigned, masked};
        if (const auto it = constCache.find(key); it != constCache.end())
            return it->second;
        const auto cOp = graph.createTemporaryOperation(op::constant);
        const auto cVal = graph.createTemporaryValue({ValueType::Logic, width, isSigned, LogicDomain::TwoState, {}});
        graph.addResult(cOp, cVal);
        graph.setAttr(cOp, "constValue", formatHexConst(width, masked));
        constCache.emplace(key, cVal);
        return cVal;
    }

    ValueId getBitNot(ValueId v, OperationId provenance, uint32_t cacheRegion)
    {
        const auto c = stripCopy(graph, v);
        const NotKey key{cacheRegion, c.index};
        if (const auto it = notCache.find(key); it != notCache.end())
            return it->second;
        const auto nOp = graph.createTemporaryOperation(op::bitNot);
        const auto nVal = graph.createTemporaryValue({ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
        graph.addOperand(nOp, c);
        graph.addResult(nOp, nVal);
        core::detail::mergeFirrtlProvenance(graph, nOp, provenance);
        tagRegion(nOp, cacheRegion);
        notCache.emplace(key, nVal);
        return nVal;
    }

    ValueId getBitSlice(ValueId word, int32_t bit, OperationId provenance, uint32_t cacheRegion)
    {
        const SliceBitKey key{cacheRegion, word.index, bit};
        if (const auto it = sliceBitCache.find(key); it != sliceBitCache.end())
            return it->second;
        const auto sOp = graph.createTemporaryOperation(op::sliceStatic);
        const auto sVal = graph.createTemporaryValue({ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
        graph.addOperand(sOp, word);
        graph.addResult(sOp, sVal);
        graph.setAttr(sOp, "sliceStart", static_cast<int64_t>(bit));
        graph.setAttr(sOp, "sliceEnd", static_cast<int64_t>(bit));
        core::detail::mergeFirrtlProvenance(graph, sOp, provenance);
        tagRegion(sOp, cacheRegion);
        sliceBitCache.emplace(key, sVal);
        return sVal;
    }

    ValueId getMaskedWord(ValueId word, uint64_t mask, OperationId provenance, uint32_t cacheRegion)
    {
        const int32_t w = graph.valueWidth(word);
        const uint64_t full = widthMask64(w);
        mask &= full;
        if (mask == full) return word;
        const MaskKey key{cacheRegion, word.index, mask};
        if (const auto it = maskCache.find(key); it != maskCache.end())
            return it->second;
        const bool isSigned = graph.valueSigned(word);
        const auto maskConst = getConst(w, mask, isSigned);
        const auto aOp = graph.createTemporaryOperation(op::bitAnd);
        const auto aVal = graph.createTemporaryValue({ValueType::Logic, w, isSigned, LogicDomain::TwoState, {}});
        graph.addOperand(aOp, word);
        graph.addOperand(aOp, maskConst);
        graph.addResult(aOp, aVal);
        core::detail::mergeFirrtlProvenance(graph, aOp, provenance);
        tagRegion(aOp, cacheRegion);
        maskCache.emplace(key, aVal);
        return aVal;
    }

    ValueId emitWordPred(const WordPred& pred, OperationId provenance, uint32_t cacheRegion)
    {
        const int32_t w = graph.valueWidth(pred.word);
        const uint64_t full = widthMask64(w);
        const uint64_t mask = pred.mask & full;
        const uint64_t pat = pred.pattern & mask;
        if (mask == 0)
            return getConst(1, pred.negated ? 0 : 1, false);

        // Single-bit mask: normalize to positive slice or bitNot(slice) (1 op instead of 2!).
        if (std::has_single_bit(mask)) {
            const int32_t bit = std::countr_zero(mask);
            const bool wantOne = ((pat != 0) != pred.negated);
            const auto bitVal = getBitSlice(pred.word, bit, provenance, cacheRegion);
            return wantOne ? bitVal : getBitNot(bitVal, provenance, cacheRegion);
        }

        const EqKey key{cacheRegion, pred.word.index, mask, pat, pred.negated};
        if (const auto it = predCache.find(key); it != predCache.end())
            return it->second;

        const bool isSigned = graph.valueSigned(pred.word);
        const auto lhs = getMaskedWord(pred.word, mask, provenance, cacheRegion);
        const auto rhs = getConst(w, pat, isSigned);
        const auto cmpOp = graph.createTemporaryOperation(pred.negated ? op::ne : op::eq);
        const auto cmpVal = graph.createTemporaryValue({ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
        graph.addOperand(cmpOp, lhs);
        graph.addOperand(cmpOp, rhs);
        graph.addResult(cmpOp, cmpVal);
        core::detail::mergeFirrtlProvenance(graph, cmpOp, provenance);
        tagRegion(cmpOp, cacheRegion);
        predCache.emplace(key, cmpVal);
        return cmpVal;
    }

    ValueId getBinOp1(OperationKind kind, ValueId a, ValueId b, OperationId provenance, uint32_t cacheRegion)
    {
        if (a == b) return a;
        const uint32_t ia = a.index;
        const uint32_t ib = b.index;
        const BinOpKey key{cacheRegion, static_cast<uint32_t>(kind), std::min(ia, ib), std::max(ia, ib)};
        if (const auto it = binOpCache.find(key); it != binOpCache.end())
            return it->second;
        const auto bOp = graph.createTemporaryOperation(kind);
        const auto bVal = graph.createTemporaryValue({ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
        graph.addOperand(bOp, a);
        graph.addOperand(bOp, b);
        graph.addResult(bOp, bVal);
        core::detail::mergeFirrtlProvenance(graph, bOp, provenance);
        tagRegion(bOp, cacheRegion);
        binOpCache.emplace(key, bVal);
        return bVal;
    }

    ValueId emitPrefixBinary(OperationKind kind, std::vector<ValueId> terms, OperationId provenance, uint32_t cacheRegion)
    {
        if (terms.empty())
            return getConst(1, kind == op::bitAnd ? 1 : 0, false);
        // Sort by descending fanout (shared terms first!) then ValueId index so
        // overlapping conjunctions/disjunctions share prefixes when prefixFactor=true.
        std::ranges::sort(terms, [&](ValueId lhs, ValueId rhs) {
            const auto ul = graph.valueUsers(lhs).size();
            const auto ur = graph.valueUsers(rhs).size();
            if (ul != ur) return ul > ur;
            return lhs.index < rhs.index;
        });
        ValueId acc = terms.front();
        for (std::size_t i = 1; i < terms.size(); ++i)
            acc = getBinOp1(kind, acc, terms[i], provenance, cacheRegion);
        return acc;
    }

    ValueId emitBalancedBinary(OperationKind kind, std::vector<ValueId> terms, OperationId provenance, uint32_t cacheRegion)
    {
        if (terms.empty())
            return getConst(1, kind == op::bitAnd ? 1 : 0, false);
        while (terms.size() > 1) {
            std::vector<ValueId> next;
            next.reserve((terms.size() + 1) / 2);
            for (std::size_t i = 0; i + 1 < terms.size(); i += 2)
                next.push_back(getBinOp1(kind, terms[i], terms[i + 1], provenance, cacheRegion));
            if (terms.size() % 2 == 1)
                next.push_back(terms.back());
            terms = std::move(next);
        }
        return terms.front();
    }

    void rewriteOpToValue(OperationId opId, ValueId target)
    {
        graph.eraseAttr(opId, partition::decodeFamilyAttr);
        graph.eraseAttr(opId, "constValue");
        graph.eraseAttr(opId, "sliceStart");
        graph.eraseAttr(opId, "sliceEnd");
        graph.replaceOperands(opId, std::span(&target, 1));
        graph.setOpKind(opId, op::assign);
    }

    void rewriteOpToConstBit(OperationId opId, bool bit)
    {
        graph.eraseAttr(opId, partition::decodeFamilyAttr);
        graph.eraseAttr(opId, regionAttr);
        graph.eraseAttr(opId, "sliceStart");
        graph.eraseAttr(opId, "sliceEnd");
        graph.replaceOperands(opId, {});
        graph.setOpKind(opId, op::constant);
        graph.setAttr(opId, "constValue", bit ? std::string("1'h1") : std::string("1'h0"));
    }
};

struct WordMatchStats {
    std::size_t concatWordMatch = 0;
    std::size_t concatConstReduce = 0;
    std::size_t andWordLifts = 0;
    std::size_t andRejected = 0;
    std::size_t andContradictions = 0;
    std::size_t orNegWordLifts = 0;
    std::size_t orCubeMinimizations = 0;
    std::size_t orPriorityProtected = 0;
    std::size_t orRejected = 0;
    std::size_t orTautologies = 0;
    std::size_t cubesRemoved = 0;
};

// P1.18 Opportunity Registry: Identify single-decode-family OR-trees that feed
// downstream `grhsim-simplify-priority` exclusive-mask eliminations:
//   mux(maskCond, 0, row), mux(~maskCond, row, 0), bitAnd(row, ~maskCond).
// Protecting these OR-trees from `orCubeMin` lets `priority.cpp` eliminate the
// entire mask tree + negation + gate (recovering ~20.5k eliminated ops on XiangShan!).
std::vector<uint8_t> collectProtectedPriorityMasks(
    const Graph& graph,
    const std::vector<OperationId>& order)
{
    constexpr std::size_t kMaxPriorityOrKeys = 512;
    const std::size_t opCap = idCap(graph.operations());
    const std::size_t valCap = idCap(graph.values());
    std::vector<uint8_t> protectedOr(opCap, 0);

    // 1. Discover candidate decode families: lhs -> (rowVal, key) with >= 2 distinct keys.
    struct RowCand {
        ValueId res;
        uint64_t key;
    };
    std::unordered_map<uint32_t, std::vector<RowCand>> byLhs;
    for (const auto opId : order) {
        if (graph.opKind(opId) != op::eq) continue;
        const auto results = graph.opResults(opId);
        if (results.size() != 1 || !isUnsignedBit(graph, results.front())) continue;
        const auto cmp = matchScalarConstCompare(graph, opId);
        if (cmp.status != ConstCompareStatus::ExactValue || cmp.isNe) continue;
        const ValueId lhs = stripCopy(graph, cmp.lhs);
        if (!lhs) continue;
        byLhs[lhs.index].push_back({results.front(), cmp.constant});
    }

    struct DecodeHit {
        uint32_t family = 0;
        uint64_t key = 0;
        bool valid = false;
    };
    std::vector<DecodeHit> hits(valCap);
    uint32_t nextFamily = 1;
    for (auto& [lhsIdx, rows] : byLhs) {
        if (rows.size() < partition::minDecodeRows) continue;
        std::unordered_set<uint64_t> distinctKeys;
        distinctKeys.reserve(rows.size());
        for (const auto& r : rows) distinctKeys.insert(r.key);
        if (distinctKeys.size() < partition::minDecodeRows) continue;
        const uint32_t fId = nextFamily++;
        for (const auto& r : rows) {
            if (r.res.index < valCap)
                hits[r.res.index] = {fId, r.key, true};
        }
    }
    if (nextFamily == 1) return protectedOr;

    struct FamilyOrSet {
        uint32_t family = 0;
        std::vector<uint64_t> keys;
    };
    std::unordered_map<uint32_t, FamilyOrSet> orSets;

    auto getFamilyKeys = [&](ValueId v, uint32_t& outFamily, std::span<const uint64_t>& outKeys,
                             uint64_t& singleBuf) -> bool {
        if (v.index < valCap && hits[v.index].valid) {
            outFamily = hits[v.index].family;
            singleBuf = hits[v.index].key;
            outKeys = std::span<const uint64_t>(&singleBuf, 1);
            return true;
        }
        if (const auto it = orSets.find(v.index); it != orSets.end()) {
            outFamily = it->second.family;
            outKeys = it->second.keys;
            return true;
        }
        return false;
    };

    auto excludedFromFamily = [&](ValueId cond, uint32_t family, uint64_t targetKey) -> bool {
        if (cond.index < valCap && hits[cond.index].valid)
            return hits[cond.index].family == family && hits[cond.index].key != targetKey;
        if (const auto it = orSets.find(cond.index); it != orSets.end() && it->second.family == family)
            return !std::ranges::binary_search(it->second.keys, targetKey);
        return false;
    };

    auto stripBitNot = [&](ValueId v) -> ValueId {
        const auto def = graph.valueDef(v);
        if (!def) return {};
        const auto k = graph.opKind(def);
        if (k != op::bitNot && k != op::logicNot) return {};
        const auto args = graph.opOperands(def);
        if (args.size() != 1 || !isUnsignedBit(graph, args[0])) return {};
        return args[0];
    };

    std::vector<ValueId> protectRoots;
    for (const auto opId : order) {
        const auto results = graph.opResults(opId);
        if (results.size() != 1) continue;
        const auto result = results.front();
        if (result.index >= valCap || !isUnsignedBit(graph, result)) continue;
        if (hits[result.index].valid) continue;

        const auto kind = graph.opKind(opId);
        if (sim::isWordOperation(kind)) continue;
        const auto args = graph.opOperands(opId);

        if (kind == op::assign && args.size() == 1 && isUnsignedBit(graph, args[0])) {
            if (hits[args[0].index].valid) {
                hits[result.index] = hits[args[0].index];
            } else if (const auto it = orSets.find(args[0].index); it != orSets.end()) {
                orSets.emplace(result.index, it->second);
            }
            continue;
        }

        if ((kind == op::bitOr || kind == op::logicOr) && args.size() == 2 &&
            isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
            uint32_t f0 = 0, f1 = 0;
            uint64_t b0 = 0, b1 = 0;
            std::span<const uint64_t> k0, k1;
            if (getFamilyKeys(args[0], f0, k0, b0) && getFamilyKeys(args[1], f1, k1, b1) && f0 == f1 &&
                k0.size() + k1.size() <= kMaxPriorityOrKeys) {
                std::vector<uint64_t> merged;
                merged.reserve(k0.size() + k1.size());
                std::ranges::set_union(k0, k1, std::back_inserter(merged));
                if (merged.size() <= kMaxPriorityOrKeys)
                    orSets.emplace(result.index, FamilyOrSet{f0, std::move(merged)});
            }
            continue;
        }

        if (kind == op::mux && args.size() == 3 && isUnsignedBit(graph, args[0]) &&
            isUnsignedBit(graph, args[1]) && isUnsignedBit(graph, args[2])) {
            if (isZeroLit(getLiteral(graph, args[1], 1)) && hits[args[2].index].valid) {
                const auto& t = hits[args[2].index];
                if (excludedFromFamily(args[0], t.family, t.key)) {
                    protectRoots.push_back(args[0]);
                    hits[result.index] = t;
                }
            } else if (isZeroLit(getLiteral(graph, args[2], 1)) && hits[args[1].index].valid) {
                if (const auto rawMask = stripBitNot(args[0])) {
                    const auto& t = hits[args[1].index];
                    if (excludedFromFamily(rawMask, t.family, t.key)) {
                        protectRoots.push_back(rawMask);
                        hits[result.index] = t;
                    }
                }
            }
            continue;
        }

        if ((kind == op::bitAnd || kind == op::logicAnd) && args.size() == 2 &&
            isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
            for (int side = 0; side < 2; ++side) {
                const ValueId targetVal = args[side];
                const ValueId maskVal = args[1 - side];
                if (!hits[targetVal.index].valid) continue;
                const auto rawMask = stripBitNot(maskVal);
                if (!rawMask) continue;
                const auto& t = hits[targetVal.index];
                if (excludedFromFamily(rawMask, t.family, t.key)) {
                    protectRoots.push_back(rawMask);
                    hits[result.index] = t;
                    break;
                }
            }
        }
    }

    // Walk backward from every matched priority mask root and mark all ops in its OR-tree.
    std::unordered_set<uint32_t> visitedVals;
    while (!protectRoots.empty()) {
        const ValueId v = protectRoots.back();
        protectRoots.pop_back();
        if (!v || !visitedVals.insert(v.index).second) continue;
        if (!orSets.contains(v.index)) continue;
        const auto def = graph.valueDef(v);
        if (!def || def.index >= opCap) continue;
        protectedOr[def.index] = 1;
        const auto k = graph.opKind(def);
        if (k == op::assign || k == op::bitOr || k == op::logicOr) {
            for (const auto a : graph.opOperands(def))
                protectRoots.push_back(a);
        }
    }

    return protectedOr;
}

// Try to interpret `concat(a_0, ..., a_{k-1}) == C` (or `!= C`) as a single
// masked word match `(w & M) == P` on one <=64b two-state scalar word `w`.
struct ConcatWordResult {
    bool matched = false;
    bool constantFold = false;
    bool constantVal = false;
    WordPred pred{};
};

ConcatWordResult tryMatchConcatOnSingleWord(
    const Graph& graph,
    OperationId concatOp,
    const slang::SVInt& constVal,
    bool isNe)
{
    const auto cArgs = graph.opOperands(concatOp);
    if (cArgs.size() < 2) return {};
    const int32_t totalW = static_cast<int32_t>(constVal.getBitWidth());
    int32_t bitPos = 0;
    ValueId commonWord{};
    uint64_t mask = 0;
    uint64_t pattern = 0;
    bool contradiction = false;

    // Walk LSB-to-MSB (concat operands are MSB-first in GRH).
    for (auto it = cArgs.rbegin(); it != cArgs.rend(); ++it) {
        const ValueId rawArg = *it;
        if (!isTwoStateScalar(graph, rawArg)) return {};
        const int32_t w = graph.valueWidth(rawArg);
        if (w <= 0 || bitPos + w > totalW || w > 64) return {};
        const auto expectedSlice = constVal.slice(bitPos + w - 1, bitPos);
        if (expectedSlice.hasUnknown()) return {};
        const uint64_t expBits = expectedSlice.as<uint64_t>().value() & widthMask64(w);

        const ValueId arg = stripCopy(graph, rawArg);
        const auto argDef = graph.valueDef(arg);
        if (argDef && graph.opKind(argDef) == op::constant) {
            const auto lit = getLiteral(graph, arg, 64);
            if (!lit || lit->hasUnknown()) return {};
            const uint64_t got = lit->as<uint64_t>().value() & widthMask64(w);
            if (got != expBits) contradiction = true;
            bitPos += w;
            continue;
        }

        // Check sliceStatic(word, hi, lo) or bitNot(sliceStatic(word, b, b)) or direct word.
        ValueId srcWord{};
        int32_t srcLo = 0;
        bool invertedBit = false;
        if (argDef && (graph.opKind(argDef) == op::bitNot || graph.opKind(argDef) == op::logicNot) &&
            w == 1 && graph.opOperands(argDef).size() == 1) {
            const ValueId inner = stripCopy(graph, graph.opOperands(argDef)[0]);
            const auto innerDef = graph.valueDef(inner);
            if (innerDef && graph.opKind(innerDef) == op::sliceStatic && graph.opOperands(innerDef).size() == 1) {
                const auto st = readAttribute<int64_t>(graph, innerDef, "sliceStart");
                const auto en = readAttribute<int64_t>(graph, innerDef, "sliceEnd");
                if (st && en && *st == *en && *st >= 0 && *st < 64) {
                    srcWord = stripCopy(graph, graph.opOperands(innerDef)[0]);
                    srcLo = static_cast<int32_t>(*st);
                    invertedBit = true;
                }
            }
        } else if (argDef && graph.opKind(argDef) == op::sliceStatic && graph.opOperands(argDef).size() == 1) {
            const auto st = readAttribute<int64_t>(graph, argDef, "sliceStart");
            const auto en = readAttribute<int64_t>(graph, argDef, "sliceEnd");
            if (st && en && *st >= 0 && *en >= *st && (*en - *st + 1) == w && *en < 64) {
                srcWord = stripCopy(graph, graph.opOperands(argDef)[0]);
                srcLo = static_cast<int32_t>(*st);
            }
        } else if (w <= 64) {
            srcWord = arg;
            srcLo = 0;
        }

        if (!srcWord || !isTwoStateScalar(graph, srcWord) || graph.valueWidth(srcWord) > 64)
            return {};
        if (!commonWord) commonWord = srcWord;
        else if (commonWord != srcWord) return {};

        const uint64_t fieldMask = widthMask64(w) << srcLo;
        const uint64_t fieldPat = (invertedBit ? (expBits ^ 1ULL) : expBits) << srcLo;
        if (((mask & fieldMask) & (pattern ^ fieldPat)) != 0)
            contradiction = true;
        mask |= fieldMask;
        pattern |= fieldPat;
        bitPos += w;
    }

    if (bitPos != totalW) return {};
    if (contradiction)
        return {true, true, isNe, {}};
    if (!commonWord || mask == 0)
        return {true, true, !isNe, {}};
    return {true, false, false, WordPred{commonWord, mask, pattern, isNe, true}};
}

// Pass 1: Rewrite wide/multi-bit `concat` fed into constant compare (`eq`/`ne`)
// or `reduceOr`/`reduceAnd`.
bool rewriteConcatConstCompare(
    Graph& graph,
    const std::vector<OperationId>& order,
    const std::vector<uint8_t>& fireOps,
    bool keepDeclared,
    const WordMatchOptions& options,
    Emitter& emit,
    WordMatchStats& stats)
{
    bool changed = false;
    for (const auto opId : order) {
        if (opId.index < fireOps.size() && fireOps[opId.index]) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;
        if (hasSemanticAttrs(graph, opId)) continue;
        const auto results = graph.opResults(opId);
        if (results.size() != 1 || !isUnsignedBit(graph, results.front())) continue;

        const auto kind = graph.opKind(opId);
        if (sim::isWordOperation(kind)) continue;
        const auto args = graph.opOperands(opId);

        ValueId concatVal{};
        OperationId concatOp{};
        std::optional<slang::SVInt> cmpConst;
        bool isNe = false;
        bool isReduceOr = false;
        bool isReduceAnd = false;

        if ((kind == op::eq || kind == op::ne) && args.size() == 2) {
            isNe = (kind == op::ne);
            for (int side = 0; side < 2; ++side) {
                const ValueId cand = stripCopy(graph, args[side]);
                const ValueId litV = args[1 - side];
                const auto cDef = graph.valueDef(cand);
                const auto kDef = graph.valueDef(litV);
                if (cDef && graph.opKind(cDef) == op::concat && kDef && graph.opKind(kDef) == op::constant) {
                    if (!isTwoStateScalar(graph, cand) || !isTwoStateScalar(graph, litV)) continue;
                    if (graph.valueWidth(cand) != graph.valueWidth(litV)) continue;
                    auto lit = getLiteral(graph, litV, kMaxConstWidth);
                    if (!lit || lit->hasUnknown()) continue;
                    concatVal = cand;
                    concatOp = cDef;
                    cmpConst = std::move(lit);
                    break;
                }
            }
        } else if ((kind == op::reduceOr || kind == op::reduceAnd) && args.size() == 1) {
            const ValueId cand = stripCopy(graph, args[0]);
            const auto cDef = graph.valueDef(cand);
            if (cDef && graph.opKind(cDef) == op::concat && isTwoStateScalar(graph, cand)) {
                concatVal = cand;
                concatOp = cDef;
                isReduceOr = (kind == op::reduceOr);
                isReduceAnd = (kind == op::reduceAnd);
            }
        }

        if (!concatOp) continue;
        const auto cArgs = graph.opOperands(concatOp);
        if (cArgs.size() < 2) continue;

        const uint32_t cacheRegion = emit.cacheRegionFor(opId);
        const bool singleUse = (graph.valueUsers(concatVal).size() == 1);

        // 1A. Try lifting `concat(slices of same <=64b word) ==/!= C` into ONE `(w & M) == P`!
        //     In region/private mode, keep already-shared multi-use concats intact so we
        //     never shatter an existing decodeFamily (preserving priority-mask elimination)
        //     or duplicate masks across unrelated cones.
        if (cmpConst && (options.sharing == WordMatchSharing::Global || singleUse)) {
            const auto singleWord = tryMatchConcatOnSingleWord(graph, concatOp, *cmpConst, isNe);
            if (singleWord.matched) {
                if (singleWord.constantFold) {
                    emit.rewriteOpToConstBit(opId, singleWord.constantVal);
                } else {
                    const ValueId lifted = emit.emitWordPred(singleWord.pred, opId, cacheRegion);
                    emit.rewriteOpToValue(opId, lifted);
                }
                ++stats.concatWordMatch;
                changed = true;
                continue;
            }
        }

        // 1B. Rewrite `concat != 0` / `concat == 0` / `reduceOr(concat)` and
        //     `concat == ~0` / `concat != ~0` / `reduceAnd(concat)` into balanced bitOr/bitAnd trees.
        const bool wantOr = isReduceOr || (cmpConst && isZeroLit(cmpConst));
        const bool wantAnd = isReduceAnd || (cmpConst && isAllOnesLit(cmpConst));
        if (!wantOr && !wantAnd) continue;

        const bool negateOutput = cmpConst && ((wantOr && !isNe) || (wantAnd && isNe));
        const int32_t totalW = graph.valueWidth(concatVal);
        bool allBits = true;
        bool allScalarLe64 = true;
        std::size_t nonConstCount = 0;
        for (const auto a : cArgs) {
            if (!isTwoStateScalar(graph, a)) {
                allScalarLe64 = false;
                allBits = false;
                break;
            }
            const auto ca = stripCopy(graph, a);
            if (const auto lit = getLiteral(graph, ca, kMaxConstWidth); lit && !lit->hasUnknown())
                continue;
            if (!isUnsignedBit(graph, a)) allBits = false;
            if (graph.valueWidth(a) > 64) allScalarLe64 = false;
            ++nonConstCount;
        }
        if (!allScalarLe64 || !singleUse) continue;
        // Always fire when constant-padding leaves <= 1 non-const operand (strict op
        // elimination, e.g. `concat(0, x) != 0` -> `x != 0`).
        // Both wide (>64b) and small (2..8b) 1-bit concat expansions into binary bitOr/bitAnd
        // trees are gated behind options.concatReduce (default false in region mode) so
        // wordmatch never inflates Stage-1 IR op count or Stage-2 storage-0 boundaries!
        const bool smallBitConcat = options.concatReduce && allBits && nonConstCount >= 2 && nonConstCount <= 8;
        const bool wideBitConcat = options.concatReduce && totalW > 64 && allBits;
        const bool worthwhile =
            (nonConstCount <= 1) ||
            wideBitConcat ||
            smallBitConcat;
        if (!worthwhile) continue;

        std::vector<ValueId> terms;
        terms.reserve(cArgs.size());
        std::unordered_set<uint32_t> seenTerms;
        bool shortCircuit = false;
        bool shortVal = false;

        for (const auto rawA : cArgs) {
            const ValueId a = stripCopy(graph, rawA);
            const int32_t w = graph.valueWidth(a);
            if (const auto lit = getLiteral(graph, a, kMaxConstWidth); lit && !lit->hasUnknown()) {
                if (wantOr) {
                    if (static_cast<bool>(lit->reductionOr())) {
                        shortCircuit = true;
                        shortVal = !negateOutput;
                        break;
                    }
                    continue; // 0 contributes nothing to OR.
                } else {
                    if (!static_cast<bool>(lit->reductionAnd())) {
                        shortCircuit = true;
                        shortVal = negateOutput;
                        break;
                    }
                    continue; // ~0 contributes nothing to AND.
                }
            }
            ValueId term{};
            if (isUnsignedBit(graph, a)) {
                term = a;
            } else {
                const bool isSigned = graph.valueSigned(a);
                const uint64_t targetVal = wantOr ? 0ULL : widthMask64(w);
                const auto cVal = emit.getConst(w, targetVal, isSigned);
                const auto cOp = graph.createTemporaryOperation(wantOr ? op::ne : op::eq);
                term = graph.createTemporaryValue({ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
                graph.addOperand(cOp, a);
                graph.addOperand(cOp, cVal);
                graph.addResult(cOp, term);
                core::detail::mergeFirrtlProvenance(graph, cOp, opId);
                emit.tagRegion(cOp, cacheRegion);
            }
            if (seenTerms.insert(term.index).second)
                terms.push_back(term);
        }

        if (shortCircuit) {
            emit.rewriteOpToConstBit(opId, shortVal);
        } else if (terms.empty()) {
            emit.rewriteOpToConstBit(opId, wantOr ? negateOutput : !negateOutput);
        } else {
            const auto binKind = wantOr ? op::bitOr : op::bitAnd;
            ValueId reduced = (options.prefixFactor && smallBitConcat && terms.size() <= 8)
                ? emit.emitPrefixBinary(binKind, std::move(terms), opId, cacheRegion)
                : emit.emitBalancedBinary(binKind, std::move(terms), opId, cacheRegion);
            if (negateOutput)
                reduced = emit.getBitNot(reduced, opId, cacheRegion);
            emit.rewriteOpToValue(opId, reduced);
        }
        ++stats.concatConstReduce;
        changed = true;
    }
    return changed;
}

// Extract atomic or already-propagated WordPred for any 1-bit unsigned value.
WordPred extractAtomicPred(const Graph& graph, ValueId v, const std::vector<WordPred>& table)
{
    if (!v || !isUnsignedBit(graph, v)) return {};
    if (v.index < table.size() && table[v.index].valid)
        return table[v.index];
    const ValueId c = stripCopy(graph, v);
    if (c.index < table.size() && table[c.index].valid)
        return table[c.index];
    const auto def = graph.valueDef(c);
    if (!def) return {};
    const auto kind = graph.opKind(def);
    const auto args = graph.opOperands(def);

    if (kind == op::sliceStatic && args.size() == 1) {
        const auto st = readAttribute<int64_t>(graph, def, "sliceStart");
        const auto en = readAttribute<int64_t>(graph, def, "sliceEnd");
        if (st && en && *st == *en && *st >= 0 && *st < 64) {
            const ValueId w = stripCopy(graph, args[0]);
            if (isTwoStateScalar(graph, w) && graph.valueWidth(w) > 1 && graph.valueWidth(w) <= 64)
                return WordPred{w, uint64_t{1} << *st, uint64_t{1} << *st, false, true};
        }
        return {};
    }

    if ((kind == op::bitNot || kind == op::logicNot) && args.size() == 1) {
        auto inner = extractAtomicPred(graph, args[0], table);
        if (!inner.valid) return {};
        if (std::has_single_bit(inner.mask)) {
            inner.pattern ^= inner.mask;
            return inner;
        }
        inner.negated = !inner.negated;
        return inner;
    }

    if (kind == op::eq || kind == op::ne) {
        const auto cmp = matchScalarConstCompare(graph, def);
        if (cmp.status != ConstCompareStatus::ExactValue) return {};
        const ValueId lhs = stripCopy(graph, cmp.lhs);
        const int32_t wL = graph.valueWidth(lhs);
        const auto lhsDef = graph.valueDef(lhs);

        // (w & M) == P
        if (lhsDef && graph.opKind(lhsDef) == op::bitAnd && graph.opOperands(lhsDef).size() == 2) {
            const auto aArgs = graph.opOperands(lhsDef);
            for (int side = 0; side < 2; ++side) {
                const auto kDef = graph.valueDef(aArgs[side]);
                if (kDef && graph.opKind(kDef) == op::constant) {
                    const ValueId w = stripCopy(graph, aArgs[1 - side]);
                    if (isTwoStateScalar(graph, w) && graph.valueWidth(w) == wL && wL <= 64) {
                        if (const auto mLit = getLiteral(graph, aArgs[side], 64); mLit && !mLit->hasUnknown()) {
                            const uint64_t mask = mLit->as<uint64_t>().value() & widthMask64(wL);
                            if (mask != 0 && (cmp.constant & ~mask) == 0)
                                return WordPred{w, mask, cmp.constant & mask, cmp.isNe, true};
                        }
                    }
                }
            }
        }

        // sliceStatic(w, hi, lo) == K
        if (lhsDef && graph.opKind(lhsDef) == op::sliceStatic && graph.opOperands(lhsDef).size() == 1) {
            const auto st = readAttribute<int64_t>(graph, lhsDef, "sliceStart");
            const auto en = readAttribute<int64_t>(graph, lhsDef, "sliceEnd");
            if (st && en && *st >= 0 && *en >= *st && (*en - *st + 1) == wL && *en < 64) {
                const ValueId w = stripCopy(graph, graph.opOperands(lhsDef)[0]);
                if (isTwoStateScalar(graph, w) && graph.valueWidth(w) <= 64) {
                    const uint64_t mask = widthMask64(wL) << *st;
                    const uint64_t pat = (cmp.constant & widthMask64(wL)) << *st;
                    return WordPred{w, mask, pat, cmp.isNe, true};
                }
            }
        }

        // Direct word == K (width > 1 && <= 64)
        if (wL > 1 && wL <= 64)
            return WordPred{lhs, widthMask64(wL), cmp.constant & widthMask64(wL), cmp.isNe, true};
    }

    return {};
}

struct FlatLeaf {
    ValueId value{};
    bool parentKilled = false;
};

// Flatten a 1-bit associative binary tree (AND or OR) without crossing non-matching ops.
// Tracks exact count of killed internal binary ops (root + single-use internal nodes).
void flattenLogicTree(
    const Graph& graph,
    ValueId root,
    bool isAnd,
    std::size_t maxLeaves,
    std::vector<FlatLeaf>& outLeaves,
    std::size_t& killedInternalOps)
{
    struct Frame {
        ValueId v;
        uint32_t depth;
        bool parentKilled;
    };
    killedInternalOps = 0;
    std::vector<Frame> stack;
    stack.push_back({root, 0, true});
    while (!stack.empty() && outLeaves.size() < maxLeaves) {
        const auto [rawV, depth, parentKilled] = stack.back();
        stack.pop_back();
        const ValueId v = stripCopy(graph, rawV);
        const auto def = graph.valueDef(v);
        bool split = false;
        if (def && depth < kMaxTreeDepth) {
            const auto k = graph.opKind(def);
            const bool matchKind = isAnd ? (k == op::bitAnd || k == op::logicAnd)
                                         : (k == op::bitOr || k == op::logicOr);
            const auto args = graph.opOperands(def);
            if (matchKind && args.size() == 2 && isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1]) &&
                outLeaves.size() + stack.size() + 2 <= maxLeaves) {
                const bool nodeKilled = (depth == 0) || (parentKilled && graph.valueUsers(v).size() == 1);
                if (nodeKilled) ++killedInternalOps;
                stack.push_back({args[1], depth + 1, nodeKilled});
                stack.push_back({args[0], depth + 1, nodeKilled});
                split = true;
            }
        }
        if (!split) outLeaves.push_back({v, parentKilled});
    }
}

struct Cube {
    uint64_t mask = 0;
    uint64_t pattern = 0;
    bool operator==(const Cube&) const = default;
};

// Exact Quine-McCluskey + Subsumption + Consensus literal drop on a set of
// masked equality cubes `{(w & M_i) == P_i}` over ONE word `w`.
// Returns true iff the disjunction of cubes is a tautology (always 1).
bool minimizeWordCubes(std::vector<Cube>& cubes)
{
    auto dedup = [&]() {
        std::ranges::sort(cubes, [](const Cube& a, const Cube& b) {
            if (a.mask != b.mask) return a.mask < b.mask;
            return a.pattern < b.pattern;
        });
        cubes.erase(std::unique(cubes.begin(), cubes.end()), cubes.end());
    };
    dedup();

    for (int round = 0; round < 16; ++round) {
        bool progress = false;
        for (const auto& c : cubes)
            if (c.mask == 0) return true;

        // 1. Subsumption: drop B if A implies B's superset (i.e. B => A: (M_b & M_a) == M_a && (P_b & M_a) == P_a).
        std::vector<uint8_t> dead(cubes.size(), 0);
        for (std::size_t i = 0; i < cubes.size(); ++i) {
            if (dead[i]) continue;
            for (std::size_t j = 0; j < cubes.size(); ++j) {
                if (i == j || dead[j]) continue;
                const auto& a = cubes[i];
                const auto& b = cubes[j];
                if ((b.mask & a.mask) == a.mask && (b.pattern & a.mask) == a.pattern) {
                    dead[j] = 1;
                    progress = true;
                }
            }
        }
        if (progress) {
            std::vector<Cube> kept;
            kept.reserve(cubes.size());
            for (std::size_t i = 0; i < cubes.size(); ++i)
                if (!dead[i]) kept.push_back(cubes[i]);
            cubes = std::move(kept);
        }

        // 2. Exact Distance-1 Merge: same mask M, popcount(P_a ^ P_b) == 1.
        bool mergedAny = false;
        dead.assign(cubes.size(), 0);
        std::vector<Cube> mergedOut;
        mergedOut.reserve(cubes.size());
        for (std::size_t i = 0; i < cubes.size(); ++i) {
            if (dead[i]) continue;
            bool paired = false;
            for (std::size_t j = i + 1; j < cubes.size(); ++j) {
                if (dead[j] || cubes[i].mask != cubes[j].mask) continue;
                const uint64_t diff = cubes[i].pattern ^ cubes[j].pattern;
                if (std::has_single_bit(diff)) {
                    dead[i] = 1;
                    dead[j] = 1;
                    const uint64_t newMask = cubes[i].mask & ~diff;
                    const uint64_t newPat = cubes[i].pattern & ~diff;
                    if (newMask == 0) return true;
                    mergedOut.push_back({newMask, newPat});
                    mergedAny = true;
                    paired = true;
                    break;
                }
            }
            if (!paired) mergedOut.push_back(cubes[i]);
        }
        if (mergedAny) {
            cubes = std::move(mergedOut);
            dedup();
            progress = true;
            continue;
        }

        // 3. Consensus Literal Drop: if M_b is a strict subset of M_a and they disagree
        //    on exactly ONE bit `diff` in M_b, then `B | A == B | (A with bit `diff` dropped)`!
        bool shrunkAny = false;
        for (std::size_t i = 0; i < cubes.size(); ++i) {
            for (std::size_t j = 0; j < cubes.size(); ++j) {
                if (i == j) continue;
                const auto& b = cubes[j];
                auto& a = cubes[i];
                if (a.mask == b.mask) continue;
                if ((a.mask & b.mask) == b.mask) {
                    const uint64_t diff = b.mask & (a.pattern ^ b.pattern);
                    if (std::has_single_bit(diff)) {
                        a.mask &= ~diff;
                        a.pattern &= ~diff;
                        if (a.mask == 0) return true;
                        shrunkAny = true;
                        break;
                    }
                }
            }
        }
        if (shrunkAny) {
            dedup();
            progress = true;
        }

        if (!progress) break;
    }

    for (const auto& c : cubes)
        if (c.mask == 0) return true;
    return false;
}

// Pass 2 & 3: Topological word-match lifting (`bitAnd` conjunctions & negated `bitOr`s)
// followed by exact SOP cube minimization on positive `bitOr` trees.
bool liftAndMinimizeWordMatches(
    Graph& graph,
    const std::vector<OperationId>& order,
    const std::vector<uint8_t>& fireOps,
    const std::vector<uint8_t>& protectedPriorityOr,
    bool keepDeclared,
    const WordMatchOptions& options,
    Emitter& emit,
    WordMatchStats& stats)
{
    const bool strictHygiene = (options.sharing != WordMatchSharing::Global);
    const std::size_t valCap = idCap(graph.values());
    std::vector<WordPred> preds(valCap);
    bool changed = false;

    for (const auto opId : order) {
        const auto results = graph.opResults(opId);
        if (results.size() != 1) continue;
        const ValueId result = results.front();
        if (result.index >= preds.size() || !isUnsignedBit(graph, result)) continue;

        const auto kind = graph.opKind(opId);
        if (sim::isWordOperation(kind)) continue;
        const auto args = graph.opOperands(opId);
        const bool canEdit = !(opId.index < fireOps.size() && fireOps[opId.index]) &&
                             !(keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) &&
                             !hasSemanticAttrs(graph, opId);

        // Fold impossible constant compares directly (`eq(x, out-of-range-K)`).
        if (canEdit && (kind == op::eq || kind == op::ne)) {
            const auto cmp = matchScalarConstCompare(graph, opId);
            if (cmp.status == ConstCompareStatus::AlwaysFalse || cmp.status == ConstCompareStatus::AlwaysTrue) {
                emit.rewriteOpToConstBit(opId, cmp.status == ConstCompareStatus::AlwaysTrue);
                changed = true;
                continue;
            }
        }

        // Seed atomic WordPreds (slices, nots, masked eqs, copies).
        if (kind == op::sliceStatic || kind == op::bitNot || kind == op::logicNot ||
            kind == op::eq || kind == op::ne || kind == op::assign) {
            const auto p = extractAtomicPred(graph, result, preds);
            if (p.valid) preds[result.index] = p;
            continue;
        }

        const uint32_t cacheRegion = emit.cacheRegionFor(opId);

        // Conjunction lifting: `bitAnd` / `logicAnd` of 1-bit values.
        if ((kind == op::bitAnd || kind == op::logicAnd) && args.size() == 2 &&
            isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
            const auto p0 = extractAtomicPred(graph, args[0], preds);
            const auto p1 = extractAtomicPred(graph, args[1], preds);

            // Fast path: binary merge of two positive WordPreds on the SAME word!
            if (p0.valid && p1.valid && !p0.negated && !p1.negated && p0.word == p1.word) {
                if (((p0.mask & p1.mask) & (p0.pattern ^ p1.pattern)) != 0) {
                    if (canEdit) {
                        emit.rewriteOpToConstBit(opId, false);
                        ++stats.andContradictions;
                        changed = true;
                    }
                    continue;
                }
                const WordPred merged{p0.word, p0.mask | p1.mask, p0.pattern | p1.pattern, false, true};
                preds[result.index] = merged;
                if (canEdit && options.andLift) {
                    bool accept = false;
                    if (strictHygiene) {
                        bool boundaryOk = true;
                        if (options.boundarySafe) {
                            auto leafFullyPrivate = [&](ValueId lv) -> bool {
                                if (graph.valueUsers(lv).size() != 1 ||
                                    graph.valueIsOutput(lv) || graph.valueIsInout(lv))
                                    return false;
                                const auto def = graph.valueDef(lv);
                                if (!def) return false;
                                const auto dk = graph.opKind(def);
                                if (dk == op::eq || dk == op::ne || dk == op::bitNot || dk == op::logicNot) {
                                    for (const auto a : graph.opOperands(def)) {
                                        const auto ad = graph.valueDef(a);
                                        if (ad && graph.opKind(ad) == op::sliceStatic &&
                                            (graph.valueUsers(a).size() != 1 ||
                                             graph.valueIsOutput(a) || graph.valueIsInout(a)))
                                            return false;
                                    }
                                }
                                return true;
                            };
                            // Require both merged leaves (and any intermediate sliceStatic) to be
                            // single-use so lifting never adds a new wide cross-box/cross-CCD edge!
                            boundaryOk = leafFullyPrivate(args[0]) && leafFullyPrivate(args[1]);
                        }
                        const std::size_t newOps = emit.predOpCost(merged, cacheRegion);
                        std::size_t killedOps = 1 + deadLeafOpCost(graph, args[0], true);
                        if (args[1] != args[0])
                            killedOps += deadLeafOpCost(graph, args[1], true);
                        accept = boundaryOk && (newOps < killedOps);
                        if (!accept) ++stats.andRejected;
                    } else {
                        const uint64_t full = widthMask64(graph.valueWidth(merged.word));
                        const uint64_t m = merged.mask & full;
                        const uint64_t p = merged.pattern & m;
                        const bool freeReuse =
                            std::has_single_bit(m) ||
                            emit.predCache.contains(EqKey{cacheRegion, merged.word.index, m, p, false}) ||
                            emit.maskCache.contains(MaskKey{cacheRegion, merged.word.index, m}) ||
                            m == full;
                        const bool killsLeaf =
                            (graph.valueUsers(args[0]).size() == 1) ||
                            (graph.valueUsers(args[1]).size() == 1);
                        accept = freeReuse || killsLeaf;
                    }
                    if (accept) {
                        const ValueId lifted = emit.emitWordPred(merged, opId, cacheRegion);
                        emit.rewriteOpToValue(opId, lifted);
                        ++stats.andWordLifts;
                        changed = true;
                    }
                }
                continue;
            }

            if (!canEdit) continue;

            // General path: flatten mixed `bitAnd` tree and merge any >=2 positive WordPreds per word.
            std::vector<FlatLeaf> leaves;
            leaves.reserve(16);
            std::size_t killedInternalOps = 0;
            flattenLogicTree(graph, result, true, kMaxAndLeaves, leaves, killedInternalOps);
            if (leaves.size() < 2) continue;

            struct Group {
                ValueId word{};
                uint64_t mask = 0;
                uint64_t pattern = 0;
                std::size_t count = 0;
                std::size_t deadLeaves = 0;
                std::size_t deadLeafOps = 0;
                ValueId singleLeaf{};
            };
            std::unordered_map<uint32_t, std::size_t> wordToGroup;
            std::vector<Group> groups;
            std::vector<ValueId> others;
            std::unordered_set<uint32_t> seenOthers;
            std::unordered_set<uint32_t> countedDead;
            bool contradiction = false;

            for (const auto& fl : leaves) {
                const ValueId leaf = fl.value;
                if (const auto lit = getLiteral(graph, leaf, 1); lit && !lit->hasUnknown()) {
                    if (!static_cast<bool>(lit->reductionOr())) {
                        contradiction = true;
                        break;
                    }
                    continue;
                }
                const auto lp = extractAtomicPred(graph, leaf, preds);
                if (lp.valid && !lp.negated) {
                    const std::size_t isSingle = (graph.valueUsers(leaf).size() == 1) ? 1 : 0;
                    const std::size_t dCost = countedDead.insert(leaf.index).second
                        ? deadLeafOpCost(graph, leaf, fl.parentKilled) : 0;
                    const auto [it, ins] = wordToGroup.emplace(lp.word.index, groups.size());
                    if (ins) groups.push_back({lp.word, lp.mask, lp.pattern, 1, isSingle, dCost, leaf});
                    else {
                        auto& g = groups[it->second];
                        if (((g.mask & lp.mask) & (g.pattern ^ lp.pattern)) != 0) {
                            contradiction = true;
                            break;
                        }
                        g.mask |= lp.mask;
                        g.pattern |= lp.pattern;
                        ++g.count;
                        g.deadLeaves += isSingle;
                        g.deadLeafOps += dCost;
                    }
                } else {
                    if (seenOthers.insert(leaf.index).second)
                        others.push_back(leaf);
                }
            }

            if (contradiction) {
                emit.rewriteOpToConstBit(opId, false);
                ++stats.andContradictions;
                changed = true;
                continue;
            }
            if (!options.andLift) continue;

            bool anyProfitable = false;
            if (strictHygiene) {
                bool hasMerge = false;
                bool boundaryOk = true;
                std::size_t killedOps = killedInternalOps;
                std::size_t emittedOps = (groups.size() + others.size() > 0)
                    ? (groups.size() + others.size() - 1) : 0;
                for (const auto& g : groups) {
                    if (g.count >= 2) {
                        hasMerge = true;
                        if (options.boundarySafe && g.deadLeaves < g.count) {
                            boundaryOk = false;
                            break;
                        }
                        killedOps += g.deadLeafOps;
                        const WordPred wp{g.word, g.mask, g.pattern, false, true};
                        emittedOps += emit.predOpCost(wp, cacheRegion);
                    }
                }
                anyProfitable = hasMerge && boundaryOk && (emittedOps < killedOps);
                if (hasMerge && !anyProfitable) ++stats.andRejected;
            } else {
                for (const auto& g : groups) {
                    if (g.count >= 3) {
                        anyProfitable = true;
                        break;
                    }
                    if (g.count == 2) {
                        const uint64_t full = widthMask64(graph.valueWidth(g.word));
                        const uint64_t m = g.mask & full;
                        const uint64_t p = g.pattern & m;
                        if (g.deadLeaves >= 1 || std::has_single_bit(m) || m == full ||
                            emit.predCache.contains(EqKey{cacheRegion, g.word.index, m, p, false}) ||
                            emit.maskCache.contains(MaskKey{cacheRegion, g.word.index, m})) {
                            anyProfitable = true;
                            break;
                        }
                    }
                }
            }
            if (!anyProfitable) continue;

            std::vector<ValueId> rebuilt;
            rebuilt.reserve(groups.size() + others.size());
            for (const auto& g : groups) {
                if (g.count == 1) {
                    rebuilt.push_back(g.singleLeaf);
                } else {
                    const WordPred wp{g.word, g.mask, g.pattern, false, true};
                    rebuilt.push_back(emit.emitWordPred(wp, opId, cacheRegion));
                }
            }
            for (const ValueId o : others)
                rebuilt.push_back(o);

            if (rebuilt.size() == 1 && groups.size() == 1 && others.empty())
                preds[result.index] = WordPred{groups[0].word, groups[0].mask, groups[0].pattern, false, true};

            const ValueId finalVal = emit.emitBalancedBinary(op::bitAnd, std::move(rebuilt), opId, cacheRegion);
            emit.rewriteOpToValue(opId, finalVal);
            ++stats.andWordLifts;
            changed = true;
            continue;
        }

        // Disjunction lifting (De Morgan on negated WordPreds) + SOP Cube Minimization!
        if ((kind == op::bitOr || kind == op::logicOr) && args.size() == 2 &&
            isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
            const auto p0 = extractAtomicPred(graph, args[0], preds);
            const auto p1 = extractAtomicPred(graph, args[1], preds);

            // Fast path A: De Morgan binary merge of two NEGATED WordPreds on the SAME word!
            if (p0.valid && p1.valid && p0.negated && p1.negated && p0.word == p1.word) {
                if (((p0.mask & p1.mask) & (p0.pattern ^ p1.pattern)) != 0) {
                    if (canEdit) {
                        emit.rewriteOpToConstBit(opId, true);
                        ++stats.orTautologies;
                        changed = true;
                    }
                    continue;
                }
                const WordPred merged{p0.word, p0.mask | p1.mask, p0.pattern | p1.pattern, true, true};
                preds[result.index] = merged;
                if (canEdit && options.andLift) {
                    bool accept = true;
                    if (strictHygiene) {
                        const std::size_t newOps = emit.predOpCost(merged, cacheRegion);
                        std::size_t killedOps = 1 + deadLeafOpCost(graph, args[0], true);
                        if (args[1] != args[0])
                            killedOps += deadLeafOpCost(graph, args[1], true);
                        accept = (newOps < killedOps);
                        if (!accept) ++stats.orRejected;
                    }
                    if (accept) {
                        const ValueId lifted = emit.emitWordPred(merged, opId, cacheRegion);
                        emit.rewriteOpToValue(opId, lifted);
                        ++stats.orNegWordLifts;
                        changed = true;
                    }
                }
                continue;
            }

            if (!canEdit) continue;

            // Only run full SOP flattening at OR-tree roots (not every internal node of a 100-way OR!)
            // so we get O(V) complexity!
            bool isOrRoot = true;
            for (const auto& u : graph.valueUsers(result)) {
                const auto uk = graph.opKind(u.operation);
                if ((uk == op::bitOr || uk == op::logicOr) && graph.opOperands(u.operation).size() == 2) {
                    isOrRoot = false;
                    break;
                }
            }
            if (!isOrRoot) continue;

            // P1.18 Opportunity Registry: preserve single-family decoder OR-trees
            // consumed by downstream `grhsim-simplify-priority`!
            if (strictHygiene && opId.index < protectedPriorityOr.size() && protectedPriorityOr[opId.index]) {
                ++stats.orPriorityProtected;
                continue;
            }

            std::vector<FlatLeaf> leaves;
            leaves.reserve(32);
            std::size_t killedInternalOps = 0;
            flattenLogicTree(graph, result, false, kMaxOrLeaves, leaves, killedInternalOps);
            if (leaves.size() < 2) continue;

            struct OrigCube {
                Cube cube;
                ValueId leaf;
                bool parentKilled = false;
            };
            struct PosGroup {
                ValueId word{};
                std::vector<Cube> cubes;
                std::vector<OrigCube> orig;
                bool minimized = false;
            };
            struct NegGroup {
                ValueId word{};
                uint64_t mask = 0;
                uint64_t pattern = 0;
                std::size_t count = 0;
                std::size_t deadLeafOps = 0;
                std::vector<ValueId> origLeaves;
            };

            std::unordered_map<uint32_t, std::size_t> posIdx;
            std::vector<PosGroup> posGroups;
            std::unordered_map<uint32_t, std::size_t> negIdx;
            std::vector<NegGroup> negGroups;
            std::vector<ValueId> others;
            std::unordered_set<uint32_t> seenOthers;
            std::unordered_set<uint32_t> countedDead;
            bool tautology = false;

            for (const auto& fl : leaves) {
                const ValueId leaf = fl.value;
                if (const auto lit = getLiteral(graph, leaf, 1); lit && !lit->hasUnknown()) {
                    if (static_cast<bool>(lit->reductionOr())) {
                        tautology = true;
                        break;
                    }
                    continue;
                }
                const auto lp = extractAtomicPred(graph, leaf, preds);
                if (lp.valid && !lp.negated) {
                    const auto [it, ins] = posIdx.emplace(lp.word.index, posGroups.size());
                    if (ins) posGroups.push_back({lp.word, {}, {}, false});
                    auto& pg = posGroups[it->second];
                    pg.cubes.push_back({lp.mask, lp.pattern});
                    pg.orig.push_back({{lp.mask, lp.pattern}, leaf, fl.parentKilled});
                } else if (lp.valid && lp.negated) {
                    const std::size_t dCost = countedDead.insert(leaf.index).second
                        ? deadLeafOpCost(graph, leaf, fl.parentKilled) : 0;
                    const auto [it, ins] = negIdx.emplace(lp.word.index, negGroups.size());
                    if (ins) negGroups.push_back({lp.word, lp.mask, lp.pattern, 1, dCost, {leaf}});
                    else {
                        auto& ng = negGroups[it->second];
                        if (((ng.mask & lp.mask) & (ng.pattern ^ lp.pattern)) != 0) {
                            tautology = true;
                            break;
                        }
                        ng.mask |= lp.mask;
                        ng.pattern |= lp.pattern;
                        ++ng.count;
                        ng.deadLeafOps += dCost;
                        ng.origLeaves.push_back(leaf);
                    }
                } else {
                    if (seenOthers.insert(leaf.index).second)
                        others.push_back(leaf);
                }
            }

            if (tautology) {
                emit.rewriteOpToConstBit(opId, true);
                ++stats.orTautologies;
                changed = true;
                continue;
            }

            bool improved = false;
            std::size_t removedCubes = 0;
            if (options.andLift) {
                for (const auto& ng : negGroups)
                    if (ng.count >= 2) improved = true;
            }

            if (options.cubeMin) {
                for (auto& pg : posGroups) {
                    if (pg.cubes.size() < 2 || pg.cubes.size() > kMaxCubesPerWord) continue;
                    if (minimizeWordCubes(pg.cubes)) {
                        tautology = true;
                        break;
                    }
                    if (pg.cubes.size() < pg.orig.size()) {
                        pg.minimized = true;
                        removedCubes += (pg.orig.size() - pg.cubes.size());
                        improved = true;
                    }
                }
            }

            if (tautology) {
                emit.rewriteOpToConstBit(opId, true);
                ++stats.orTautologies;
                changed = true;
                continue;
            }
            if (!improved) continue;

            // Price exact IR-op delta in strict region/private mode before emitting any new ops.
            if (strictHygiene) {
                std::size_t killedOps = killedInternalOps;
                std::size_t termCount = others.size();
                std::size_t emittedPredOps = 0;

                for (const auto& pg : posGroups) {
                    if (!pg.minimized) {
                        termCount += pg.orig.size();
                        continue;
                    }
                    termCount += pg.cubes.size();
                    std::vector<uint8_t> reused(pg.orig.size(), 0);
                    for (const auto& c : pg.cubes) {
                        bool foundOrig = false;
                        for (std::size_t idx = 0; idx < pg.orig.size(); ++idx) {
                            if (!reused[idx] && pg.orig[idx].cube == c) {
                                reused[idx] = 1;
                                foundOrig = true;
                                break;
                            }
                        }
                        if (!foundOrig) {
                            const WordPred wp{pg.word, c.mask, c.pattern, false, true};
                            emittedPredOps += emit.predOpCost(wp, cacheRegion);
                        }
                    }
                    std::unordered_set<uint32_t> killedPgLeaf;
                    for (std::size_t idx = 0; idx < pg.orig.size(); ++idx) {
                        if (!reused[idx] && killedPgLeaf.insert(pg.orig[idx].leaf.index).second)
                            killedOps += deadLeafOpCost(graph, pg.orig[idx].leaf, pg.orig[idx].parentKilled);
                    }
                }

                for (const auto& ng : negGroups) {
                    if (!options.andLift || ng.count < 2) {
                        termCount += ng.count;
                        continue;
                    }
                    termCount += 1;
                    killedOps += ng.deadLeafOps;
                    const WordPred wp{ng.word, ng.mask, ng.pattern, true, true};
                    emittedPredOps += emit.predOpCost(wp, cacheRegion);
                }

                const std::size_t emittedOps = emittedPredOps + (termCount > 0 ? (termCount - 1) : 0);
                if (emittedOps >= killedOps) {
                    ++stats.orRejected;
                    continue;
                }
            }

            std::vector<ValueId> rebuilt;
            for (const auto& pg : posGroups) {
                if (!pg.minimized) {
                    for (const auto& oc : pg.orig)
                        rebuilt.push_back(oc.leaf);
                    continue;
                }
                std::vector<uint8_t> reused(pg.orig.size(), 0);
                for (const auto& c : pg.cubes) {
                    ValueId existing{};
                    for (std::size_t idx = 0; idx < pg.orig.size(); ++idx) {
                        if (!reused[idx] && pg.orig[idx].cube == c) {
                            reused[idx] = 1;
                            existing = pg.orig[idx].leaf;
                            break;
                        }
                    }
                    if (existing) {
                        rebuilt.push_back(existing);
                    } else {
                        const WordPred wp{pg.word, c.mask, c.pattern, false, true};
                        rebuilt.push_back(emit.emitWordPred(wp, opId, cacheRegion));
                    }
                }
            }
            for (const auto& ng : negGroups) {
                if (!options.andLift || ng.count < 2) {
                    for (const ValueId ol : ng.origLeaves)
                        rebuilt.push_back(ol);
                } else {
                    const WordPred wp{ng.word, ng.mask, ng.pattern, true, true};
                    rebuilt.push_back(emit.emitWordPred(wp, opId, cacheRegion));
                }
            }
            for (const ValueId o : others)
                rebuilt.push_back(o);

            if (rebuilt.size() == 1 && posGroups.size() == 1 && posGroups[0].cubes.size() == 1 &&
                negGroups.empty() && others.empty()) {
                preds[result.index] = WordPred{posGroups[0].word, posGroups[0].cubes[0].mask,
                                               posGroups[0].cubes[0].pattern, false, true};
            }

            const ValueId finalVal = emit.emitBalancedBinary(op::bitOr, std::move(rebuilt), opId, cacheRegion);
            emit.rewriteOpToValue(opId, finalVal);
            if (removedCubes > 0) {
                ++stats.orCubeMinimizations;
                stats.cubesRemoved += removedCubes;
            } else {
                ++stats.orNegWordLifts;
            }
            changed = true;
        }
    }

    return changed;
}

} // namespace

bool rewriteWordMatches(Graph& graph, std::size_t threads, bool keepDeclared, const WordMatchOptions& options)
{
    if (!options.enabled)
        return false;
    if (graph.metadata(fixedPointBodyMetadata) == AttributeValue(true))
        return false;

    const auto fireOps = collectFireOps(graph);
    const auto order = topologicalOrder(graph);
    std::vector<uint32_t> regions;
    if (options.sharing == WordMatchSharing::Region)
        regions = computeRegionIds(graph, order);
    Emitter emit(graph, options.sharing, std::move(regions));
    WordMatchStats stats;

    bool changed = false;
    changed |= rewriteConcatConstCompare(graph, order, fireOps, keepDeclared, options, emit, stats);
    if (changed) {
        // Refresh topological order (and region IDs) after Pass 1 inserted ops
        // so Pass 2/3 can lift & minimize the newly exposed trees immediately!
        const auto fireOps2 = collectFireOps(graph);
        const auto order2 = topologicalOrder(graph);
        if (options.sharing == WordMatchSharing::Region)
            emit.updateRegions(computeRegionIds(graph, order2));
        const auto protPrio2 = (options.sharing != WordMatchSharing::Global)
            ? collectProtectedPriorityMasks(graph, order2) : std::vector<uint8_t>{};
        changed |= liftAndMinimizeWordMatches(graph, order2, fireOps2, protPrio2, keepDeclared, options, emit, stats);
    } else {
        const auto protPrio = (options.sharing != WordMatchSharing::Global)
            ? collectProtectedPriorityMasks(graph, order) : std::vector<uint8_t>{};
        changed |= liftAndMinimizeWordMatches(graph, order, fireOps, protPrio, keepDeclared, options, emit, stats);
    }

    if (changed) {
        cheapenGraph(graph, threads, keepDeclared);
        shareGraph(graph, threads, keepDeclared);
        eliminateDeadCode(graph, threads, false, keepDeclared);
        refreshReadAccesses(graph);
        if (graph.metadata(partition::decodeFamilyCountMetadata).has_value())
            partition::annotateDecodeFamilies(graph);
    }

    if (const auto* dbg = std::getenv("GRHSIM_WORDMATCH_DEBUG"); dbg && std::string_view(dbg) != "0") {
        const char* modeName =
            options.sharing == WordMatchSharing::Global ? "global"
            : (options.sharing == WordMatchSharing::Region ? "region" : "private");
        std::fprintf(stderr,
            "[grhsim-simplify-wordmatch] sharing=%s concatReduce=%d prefixFactor=%d andLift=%d cubeMin=%d | "
            "concatWord=%zu concatReduce=%zu andLift=%zu andRej=%zu andContra=%zu "
            "orNegLift=%zu orCubeMin=%zu orPrioProt=%zu orRej=%zu cubesRemoved=%zu orTaut=%zu\n",
            modeName, int(options.concatReduce), int(options.prefixFactor),
            int(options.andLift), int(options.cubeMin),
            stats.concatWordMatch, stats.concatConstReduce, stats.andWordLifts, stats.andRejected,
            stats.andContradictions, stats.orNegWordLifts, stats.orCubeMinimizations,
            stats.orPriorityProtected, stats.orRejected, stats.cubesRemoved, stats.orTautologies);
    }
    return changed;
}

} // namespace wolvrix::lib::transform::simplify
