#include "core/generation_options.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

std::size_t mixHash(std::size_t h, std::size_t v) noexcept
{
    return h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
}

bool isU1(const Graph& graph, ValueId v) noexcept
{
    return v &&
           graph.valueType(v) == ValueType::Logic &&
           graph.valueDomain(v) == LogicDomain::TwoState &&
           graph.valueShape(v).empty() &&
           graph.valueWidth(v) == 1 &&
           !graph.valueSigned(v);
}

bool isTwoStateScalarLogic(const Graph& graph, ValueId v) noexcept
{
    return v &&
           graph.valueType(v) == ValueType::Logic &&
           graph.valueDomain(v) == LogicDomain::TwoState &&
           graph.valueShape(v).empty() &&
           graph.valueWidth(v) > 0;
}

ValueId unwrapU1Assign(const Graph& graph, ValueId v) noexcept
{
    for (unsigned step = 0; step < 8; ++step) {
        const auto def = graph.valueDef(v);
        if (!def || graph.opKind(def) != grh::op::assign) break;
        const auto args = graph.opOperands(def);
        if (args.size() != 1 || !isU1(graph, args[0])) break;
        v = args[0];
    }
    return v;
}

slang::SVInt parseTwoStateLiteral(std::string_view text, int32_t width)
{
    slang::SVInt bits(width, 0, false);
    if (text == "'1") {
        bits = ~bits;
    } else if (text == "x" || text == "X" || text == "'x" || text == "'X" ||
               text == "z" || text == "Z" || text == "?" || text == "'z" || text == "'Z" ||
               text == "'0") {
        // Two-state flattens x/z to 0.
    } else {
        bits = slang::SVInt::fromString(text);
        bits.setSigned(false);
        bits = bits.resize(width);
    }
    bits.flattenUnknowns();
    return bits;
}

std::optional<uint8_t> constantU1(const Graph& graph, ValueId v)
{
    v = unwrapU1Assign(graph, v);
    if (!isU1(graph, v)) return std::nullopt;
    const auto def = graph.valueDef(v);
    if (!def || graph.opKind(def) != grh::op::constant) return std::nullopt;
    const auto lit = graph.opAttrRange(def).find("constValue");
    if (!lit) return std::nullopt;
    const auto bits = parseTwoStateLiteral(lit->value().asString(), 1);
    return static_cast<uint8_t>(bits.as<uint64_t>().value_or(0) & 1ULL);
}

struct SliceInfo {
    ValueId src{};
    int64_t bit = -1;
};

std::optional<SliceInfo> matchBitSlice(const Graph& graph, ValueId v)
{
    v = unwrapU1Assign(graph, v);
    if (!isU1(graph, v)) return std::nullopt;
    const auto def = graph.valueDef(v);
    if (!def || graph.opKind(def) != grh::op::sliceStatic) return std::nullopt;
    const auto args = graph.opOperands(def);
    if (args.size() != 1) return std::nullopt;
    const ValueId src = args[0];
    if (!isTwoStateScalarLogic(graph, src)) return std::nullopt;
    const auto lo = readAttribute<int64_t>(graph, def, "sliceStart").value_or(-1);
    const auto hi = readAttribute<int64_t>(graph, def, "sliceEnd").value_or(-1);
    if (lo < 0 || lo != hi || lo >= graph.valueWidth(src)) return std::nullopt;
    return SliceInfo{src, lo};
}

struct EqConstInfo {
    ValueId src{};
    uint64_t val = 0;
    bool isNe = false;
};

std::optional<EqConstInfo> matchEqConst(const Graph& graph, ValueId v)
{
    v = unwrapU1Assign(graph, v);
    if (!isU1(graph, v)) return std::nullopt;
    const auto def = graph.valueDef(v);
    if (!def) return std::nullopt;
    const auto kind = graph.opKind(def);
    if (kind != grh::op::eq && kind != grh::op::ne) return std::nullopt;
    const auto args = graph.opOperands(def);
    if (args.size() != 2) return std::nullopt;
    auto tryPair = [&](ValueId x, ValueId c) -> std::optional<EqConstInfo> {
        if (!isTwoStateScalarLogic(graph, x) || graph.valueSigned(x)) return std::nullopt;
        const int32_t xw = graph.valueWidth(x);
        if (xw < 2 || xw > 64) return std::nullopt;
        if (!isTwoStateScalarLogic(graph, c) || graph.valueSigned(c)) return std::nullopt;
        const int32_t cw = graph.valueWidth(c);
        if (cw < 1 || cw > 64) return std::nullopt;
        const auto cdef = graph.valueDef(c);
        if (!cdef || graph.opKind(cdef) != grh::op::constant) return std::nullopt;
        const auto lit = graph.opAttrRange(cdef).find("constValue");
        if (!lit) return std::nullopt;
        const uint64_t val = parseTwoStateLiteral(lit->value().asString(), cw).as<uint64_t>().value_or(0);
        if (xw < 64 && val >= (uint64_t{1} << xw)) return std::nullopt;
        return EqConstInfo{x, val, kind == grh::op::ne};
    };
    if (auto r = tryPair(args[0], args[1])) return r;
    if (auto r = tryPair(args[1], args[0])) return r;
    return std::nullopt;
}

void copyMeta(Graph& graph, OperationId dst, OperationId src)
{
    if (!dst || !src) return;
    graph.copyOpSrcLoc(dst, graph, src);
    if (const auto ann = graph.opAttrRange(src).find(sourceAttr))
        graph.setAttrView(dst, sourceAttr, ann->value());
    if (core::detail::firrtlProvenanceEnabled())
        core::detail::mergeFirrtlProvenance(graph, dst, src, true);
}

std::string makeHexLiteral(int32_t width, uint64_t value)
{
    if (width < 64) value &= (uint64_t{1} << width) - 1ULL;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d'h%llx", width, static_cast<unsigned long long>(value));
    return std::string(buf);
}

std::string makeDecLiteral(int32_t width, uint64_t value)
{
    if (width < 64) value &= (uint64_t{1} << width) - 1ULL;
    return std::to_string(width) + "'d" + std::to_string(value);
}

// Generic structural hierarchy scope extractor (zero RTL-specific strings):
// Strips the leaf register name after the last '$' (or '.'), and normalizes
// trailing digits on indexed sub-instance path components (e.g. `foo_12` -> `foo_*`)
// so sibling array instances (`entries_0..63`, `mshrs_0..15`, `slices_0..3`) share
// a scope while distant unrelated modules stay strictly separate.
std::string structuralScopeKey(std::string_view sym)
{
    const auto sep = sym.find_last_of("$.");
    if (sep == std::string_view::npos) return {};
    const std::string_view parent = sym.substr(0, sep);
    std::string out;
    out.reserve(parent.size());
    std::size_t pos = 0;
    while (pos < parent.size()) {
        const auto next = parent.find_first_of("$.", pos);
        const auto end = (next == std::string_view::npos) ? parent.size() : next;
        const std::string_view seg = parent.substr(pos, end - pos);
        // Normalize trailing `_<digits>` or pure `<digits>` segment inside hierarchy path.
        if (!seg.empty() && std::ranges::all_of(seg, [](char c) { return c >= '0' && c <= '9'; })) {
            out.push_back('*');
        } else {
            auto us = seg.rfind('_');
            if (us != std::string_view::npos && us + 1 < seg.size() &&
                std::ranges::all_of(seg.substr(us + 1), [](char c) { return c >= '0' && c <= '9'; })) {
                out.append(seg.substr(0, us + 1));
                out.push_back('*');
            } else {
                out.append(seg);
            }
        }
        if (next != std::string_view::npos) {
            out.push_back(parent[next]);
            pos = next + 1;
        } else {
            break;
        }
    }
    return out;
}

// Extract generic numeric index hint from a state symbol for canonical lane ordering
// when no explicit upstream sliceStatic or downstream concat/bitpack order exists.
int64_t extractTrailingIndexHint(std::string_view sym) noexcept
{
    // Prefer trailing `$N` or `_N` or last numeric token in the symbol.
    std::size_t i = sym.size();
    while (i > 0) {
        while (i > 0 && !(sym[i - 1] >= '0' && sym[i - 1] <= '9')) --i;
        if (i == 0) break;
        const std::size_t end = i;
        while (i > 0 && sym[i - 1] >= '0' && sym[i - 1] <= '9') --i;
        if (i == 0 || sym[i - 1] == '_' || sym[i - 1] == '$' || sym[i - 1] == '.') {
            int64_t val = 0;
            const auto [ptr, ec] = std::from_chars(sym.data() + i, sym.data() + end, val);
            if (ec == std::errc{} && ptr == sym.data() + end) return val;
        }
    }
    return -1;
}

// Compute for every operation the bitmask of static output-cone (bit 62) and
// event/clock-gate (bit 63) boundaries reachable combinationally from its results
// (stopping backward propagation at sequential state read ports).
std::vector<uint64_t> computeCombinationalBoundaryMasks(const Graph& graph)
{
    uint32_t maxOpIdx = 0;
    for (const auto op : graph.operations()) maxOpIdx = std::max(maxOpIdx, op.index + 1);
    std::vector<uint64_t> opMask(maxOpIdx, 0);
    std::vector<OperationId> queue;
    queue.reserve(maxOpIdx / 4);

    auto addSeed = [&](OperationId op, uint64_t bit) {
        if (!op || op.index >= opMask.size() || bit == 0) return;
        const uint64_t next = opMask[op.index] | bit;
        if (next != opMask[op.index]) {
            opMask[op.index] = next;
            queue.push_back(op);
        }
    };

    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind == sim::op::edgeDetect) {
            addSeed(op, uint64_t{1} << 63);
        }
        if (sim::isWriter(kind) && kind != sim::op::latchWritePort) {
            const auto args = graph.opOperands(op);
            if (!args.empty()) {
                if (const auto fdef = graph.valueDef(args[0]); fdef) {
                    addSeed(fdef, uint64_t{1} << 63);
                }
            }
        }
        for (const auto res : graph.opResults(op)) {
            if (graph.valueIsOutput(res) || graph.valueIsInout(res)) {
                addSeed(op, uint64_t{1} << 62);
            }
        }
    }

    // Reverse bitmask propagation: stops at sequential read ports (records their reader mask
    // without propagating across clock-cycle boundaries).
    std::size_t qHead = 0;
    while (qHead < queue.size()) {
        const OperationId cur = queue[qHead++];
        const uint64_t curMask = opMask[cur.index];
        const auto curKind = graph.opKind(cur);
        if (grh::isRegisterReadPortKind(curKind) || curKind == grh::op::latchReadPort ||
            curKind == grh::op::registerDecl || curKind == grh::op::latch) {
            continue;
        }
        for (const auto arg : graph.opOperands(cur)) {
            const auto def = graph.valueDef(arg);
            if (!def || def.index >= opMask.size()) continue;
            const uint64_t next = opMask[def.index] | curMask;
            if (next != opMask[def.index]) {
                opMask[def.index] = next;
                const auto dk = graph.opKind(def);
                if (!grh::isRegisterReadPortKind(dk) && dk != grh::op::latchReadPort &&
                    dk != grh::op::registerDecl && dk != grh::op::latch) {
                    queue.push_back(def);
                }
            }
        }
    }
    return opMask;
}

struct StateEntry {
    OperationId decl{};
    std::string name;
    std::vector<OperationId> readers;
    std::vector<OperationId> writers;
};

struct WriterRec {
    OperationId op{};
    int64_t order = 0;
    ValueId fire{};
    ValueId enable{};
    ValueId data{};
};

struct CandidateState {
    std::size_t stateIdx = 0;
    OperationId decl{};
    uint8_t initBit = 0;
    int32_t warmIsland = -1;
    std::size_t readerUses = 0;
    std::vector<OperationId> readers;
    std::vector<WriterRec> writers;
    // Optional direct source-slice alignment hints
    ValueId sliceSrc{};
    int64_t sliceLane = -1;
    // Optional one-hot equality decoder alignment hint (eq(X, const_k))
    ValueId eqSrc{};
    int64_t eqLane = -1;
    // Optional downstream concat/bitpack alignment hint
    OperationId sinkPackOp{};
    int64_t sinkPackBit = -1;
};

bool isCommutativeKind(OperationKind k) noexcept
{
    return k == grh::op::bitAnd || k == grh::op::bitOr || k == grh::op::bitXor ||
           k == grh::op::bitXnor || k == grh::op::logicAnd || k == grh::op::logicOr ||
           k == grh::op::eq || k == grh::op::ne || k == grh::op::add || k == grh::op::mul;
}

class StructHasher {
public:
    explicit StructHasher(const Graph& graph) : graph_(graph) {}

    uint64_t hash(ValueId v, unsigned depth)
    {
        v = unwrapU1Assign(graph_, v);
        const uint64_t key = (uint64_t{v.index} << 4) | std::min(depth, 15u);
        if (const auto it = memo_.find(key); it != memo_.end()) return it->second;
        const uint64_t h = compute(v, depth);
        memo_.emplace(key, h);
        return h;
    }

private:
    uint64_t compute(ValueId v, unsigned depth)
    {
        const auto w = static_cast<uint64_t>(graph_.valueWidth(v));
        const uint64_t sgn = graph_.valueSigned(v) ? 1ULL : 0ULL;
        const uint64_t arr = graph_.valueShape(v).empty() ? 0ULL : 1ULL;
        const auto def = graph_.valueDef(v);
        if (!def) {
            uint64_t h = 0x1001ULL;
            h = mixHash(h, w);
            h = mixHash(h, (sgn << 1) | arr);
            return h;
        }
        const auto kind = graph_.opKind(def);
        if (kind == grh::op::registerReadPort || kind == grh::op::latchReadPort) {
            uint64_t h = 0x2002ULL;
            h = mixHash(h, w);
            h = mixHash(h, (sgn << 1) | arr);
            return h;
        }
        if (kind == grh::op::constant) {
            uint64_t h = 0x3003ULL;
            h = mixHash(h, w);
            return h;
        }
        const auto args = graph_.opOperands(def);
        if (depth == 0) {
            uint64_t h = 0x4004ULL;
            h = mixHash(h, static_cast<std::size_t>(kind));
            h = mixHash(h, w);
            h = mixHash(h, args.size());
            return h;
        }
        if (kind == grh::op::sliceStatic && args.size() == 1) {
            uint64_t h = 0x5005ULL;
            h = mixHash(h, w);
            h = mixHash(h, static_cast<std::size_t>(graph_.valueWidth(args[0])));
            h = mixHash(h, hash(args[0], depth - 1));
            return h;
        }
        uint64_t h = 0x6006ULL;
        h = mixHash(h, static_cast<std::size_t>(kind));
        h = mixHash(h, w);
        if (args.size() == 2 && isCommutativeKind(kind)) {
            uint64_t h0 = hash(args[0], depth - 1);
            uint64_t h1 = hash(args[1], depth - 1);
            if (h0 > h1) std::swap(h0, h1);
            h = mixHash(h, h0);
            h = mixHash(h, h1);
        } else if (args.size() <= 8) {
            std::array<uint64_t, 8> ch{};
            for (std::size_t i = 0; i < args.size(); ++i) ch[i] = hash(args[i], depth - 1);
            if (isCommutativeKind(kind)) std::sort(ch.begin(), ch.begin() + args.size());
            for (std::size_t i = 0; i < args.size(); ++i) h = mixHash(h, ch[i]);
        } else {
            h = mixHash(h, args.size());
            h = mixHash(h, hash(args.front(), depth - 1));
            h = mixHash(h, hash(args.back(), depth - 1));
        }
        return h;
    }

    const Graph& graph_;
    std::unordered_map<uint64_t, uint64_t> memo_;
};

struct ChunkPlan {
    std::size_t chunkId = 0;
    std::vector<const CandidateState*> lanes;
    int32_t width = 0;
    uint64_t initWord = 0;
    OperationId packedDecl{};
    ValueId packedRead{};
    std::string packedName;
    bool local = false;
    bool recovered = false;
    std::size_t dryCollapsed = 0;
    std::size_t dryWordOps = 0;
    std::size_t dryPackLeaves = 0;
    std::size_t dryAlignedSlices = 0;
    std::size_t dryPackedReads = 0;
    std::size_t dryOneHot = 0;
    std::size_t emittedUnmasked = 0;
    std::size_t emittedMasked = 0;
};

struct TupleHash {
    std::size_t operator()(const std::vector<ValueId>& v) const noexcept
    {
        std::size_t h = v.size() * 0x9e3779b97f4a7c15ULL;
        for (const auto x : v) h = mixHash(h, x.index);
        return h;
    }
};

struct DryRunCost {
    std::size_t maskedWriters = 0;
    std::size_t sharedInputs = 0;
    std::size_t collapsedOps = 0;
    std::size_t createdWordOps = 0;
    std::size_t boundaryPackLeaves = 0;
    std::size_t alignedSliceHits = 0;
    std::size_t packedReadHits = 0;
    std::size_t oneHotHits = 0;
    std::size_t logicLevels = 0;
    bool malformedDepth1BinarySlice = false;
};

struct PlanResult {
    double vecCost = 0.0;
    double scalarCost = 0.0;
    bool recurse = false;
    std::size_t deadSaved = 0;
    std::size_t wordOps = 0;
    std::size_t packLeaves = 0;
    std::size_t alignedSliceHits = 0;
    std::size_t packedReadHits = 0;
    std::size_t oneHotHits = 0;
};

struct PackedLaneLoc {
    std::size_t chunkId = 0;
    int32_t lane = 0;
};

// Exact top-down topological propagation to determine which 1-bit values are
// 100% exclusively owned by the erased writers of a set of chunks (so vectorizing
// through them is guaranteed to make their defining scalar ops dead!).
std::unordered_set<uint32_t> computeExclusivelyOwned(
    const Graph& graph,
    const std::vector<ChunkPlan>& chunks,
    const std::vector<uint8_t>* keepMask,
    const std::unordered_set<ValueId, ValueIdHash>& externalVals,
    bool keepDeclared)
{
    std::unordered_map<uint32_t, std::size_t> deadUsers;
    std::unordered_set<uint32_t> deadOps;
    std::unordered_set<uint32_t> ownedVals;
    std::vector<ValueId> worklist;

    auto markConsumed = [&](ValueId v, OperationId consumer) {
        if (!v || !isU1(graph, v)) return;
        // Count each distinct user edge from consumer (note: a single op can reference v twice).
        ++deadUsers[v.index];
        worklist.push_back(v);
    };

    for (std::size_t cid = 0; cid < chunks.size(); ++cid) {
        if (keepMask && !(*keepMask)[cid]) continue;
        for (const auto* cand : chunks[cid].lanes) {
            for (const auto& wr : cand->writers) {
                if (!deadOps.insert(wr.op.index).second) continue;
                const auto args = graph.opOperands(wr.op);
                markConsumed(args[1], wr.op);
                markConsumed(args[2], wr.op);
            }
        }
    }

    auto isVectorizableDef = [&](OperationId def, bool& propagateOperands) -> bool {
        propagateOperands = true;
        const auto k = graph.opKind(def);
        if (k == grh::op::assign) return graph.opOperands(def).size() == 1 && isU1(graph, graph.opOperands(def)[0]);
        if (k == grh::op::sliceStatic) {
            propagateOperands = false;
            return matchBitSlice(graph, graph.opResults(def).front()).has_value();
        }
        if (k == grh::op::bitNot || k == grh::op::logicNot) {
            const auto a = graph.opOperands(def);
            return a.size() == 1 && isU1(graph, a[0]);
        }
        if (k == grh::op::bitAnd || k == grh::op::bitOr || k == grh::op::bitXor ||
            k == grh::op::bitXnor || k == grh::op::logicAnd || k == grh::op::logicOr) {
            const auto a = graph.opOperands(def);
            return a.size() == 2 && isU1(graph, a[0]) && isU1(graph, a[1]);
        }
        if (k == grh::op::eq || k == grh::op::ne) {
            const auto a = graph.opOperands(def);
            if (a.size() == 2 && isU1(graph, a[0]) && isU1(graph, a[1])) return true;
            if (matchEqConst(graph, graph.opResults(def).front()).has_value()) {
                // Wide eq(X, const) can collapse into shl(1, X) without killing X's producer.
                propagateOperands = false;
                return true;
            }
            return false;
        }
        if (k == grh::op::mux) {
            const auto a = graph.opOperands(def);
            return a.size() == 3 && isU1(graph, a[0]) && isU1(graph, a[1]) && isU1(graph, a[2]);
        }
        return false;
    };

    while (!worklist.empty()) {
        const ValueId v = worklist.back();
        worklist.pop_back();
        if (ownedVals.contains(v.index)) continue;
        if (graph.valueIsInput(v) || graph.valueIsOutput(v) || graph.valueIsInout(v) || externalVals.contains(v))
            continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(v))) continue;
        const auto users = graph.valueUsers(v);
        if (users.empty() || deadUsers[v.index] < users.size()) continue;
        const auto def = graph.valueDef(v);
        if (!def) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(def))) continue;
        if (graph.opResults(def).size() != 1) continue;
        bool propagateOperands = true;
        if (!isVectorizableDef(def, propagateOperands)) continue;
        ownedVals.insert(v.index);
        if (propagateOperands && deadOps.insert(def.index).second) {
            for (const auto arg : graph.opOperands(def)) {
                markConsumed(arg, def);
            }
        }
    }
    return ownedVals;
}

class ConeVectorizer {
public:
    ConeVectorizer(
        Graph& graph,
        StructHasher& hasher,
        const std::unordered_map<uint32_t, PackedLaneLoc>& readValToLoc,
        const std::vector<ChunkPlan>& chunks,
        const std::unordered_set<uint32_t>& exclusivelyOwned,
        unsigned maxDepth,
        bool optCut = true,
        double packLeafWeight = 2.6)
        : graph_(graph),
          hasher_(hasher),
          readValToLoc_(readValToLoc),
          chunks_(chunks),
          exclusivelyOwned_(exclusivelyOwned),
          maxDepth_(maxDepth),
          optCut_(optCut),
          packLeafWeight_(packLeafWeight)
    {
    }

    DryRunCost dryRunChunk(const ChunkPlan& chunk)
    {
        DryRunCost cost{};
        const std::size_t w = chunk.lanes.size();
        const std::size_t numWriters = chunk.lanes.front()->writers.size();
        for (std::size_t p = 0; p < numWriters; ++p) {
            std::vector<ValueId> ens(w), datas(w);
            for (std::size_t k = 0; k < w; ++k) {
                ens[k] = unwrapU1Assign(graph_, chunk.lanes[k]->writers[p].enable);
                datas[k] = unwrapU1Assign(graph_, chunk.lanes[k]->writers[p].data);
            }
            // Uniform broadcasts preserve sharing. Nonuniform inputs still
            // needed by scalar users can require both scalar and packed logic.
            for (const auto* tuple : {&ens, &datas}) {
                if (allIdentical(*tuple)) continue;
                for (auto v : *tuple) {
                    if (exclusivelyOwned_.contains(v.index) || graph_.valueUsers(v).size() < 2) continue;
                    const auto def = graph_.valueDef(v);
                    if (def && graph_.opKind(def) != grh::op::constant) ++cost.sharedInputs;
                }
            }
            // Check malformed depth-1 binary slice mismatch (e.g. a[j] ^ b[j'] with j' != j).
            if (numWriters == 1 && allIdentical(ens)) {
                checkDepth1SliceMismatch(datas, cost);
            }
            if (!allIdentical(ens)) {
                ++cost.maskedWriters;
                const auto pe = planTuple(ens, 0);
                cost.collapsedOps += pe.deadSaved;
                cost.createdWordOps += pe.wordOps + 1; // + reduceOr(EN)
                cost.boundaryPackLeaves += pe.packLeaves;
                cost.alignedSliceHits += pe.alignedSliceHits;
                cost.packedReadHits += pe.packedReadHits;
                cost.oneHotHits += pe.oneHotHits;
            }
            const auto pd = planTuple(datas, 0);
            cost.collapsedOps += pd.deadSaved;
            cost.createdWordOps += pd.wordOps;
            cost.boundaryPackLeaves += pd.packLeaves;
            cost.alignedSliceHits += pd.alignedSliceHits;
            cost.packedReadHits += pd.packedReadHits;
            cost.oneHotHits += pd.oneHotHits;
        }
        return cost;
    }

    ValueId emitTuple(const std::vector<ValueId>& rawLanes, OperationId origin, unsigned depth = 0)
    {
        const std::size_t w = rawLanes.size();
        std::vector<ValueId> lanes(w);
        for (std::size_t k = 0; k < w; ++k) lanes[k] = unwrapU1Assign(graph_, rawLanes[k]);

        if (const auto it = cache_.find(lanes); it != cache_.end()) return it->second;

        const ValueId result = emitTupleImpl(lanes, origin, depth);
        cache_.emplace(std::move(lanes), result);
        return result;
    }

    std::size_t createdWordOps() const noexcept { return statsWordOps_; }
    std::size_t createdPackOps() const noexcept { return statsPackOps_; }
    std::size_t createdPackLeaves() const noexcept { return statsPackLeaves_; }
    std::size_t collapsedLogicOps() const noexcept { return statsCollapsedLogic_; }
    std::size_t collapsedSingleUserOps() const noexcept { return statsSingleUser_; }
    std::size_t collapsedMultiUserOps() const noexcept { return statsMultiUser_; }
    std::size_t oneHotDecoders() const noexcept { return statsOneHot_; }
    const std::map<OperationKind, std::size_t>& boundaryLeafKinds() const noexcept { return boundaryKinds_; }

private:
    static bool allIdentical(const std::vector<ValueId>& v) noexcept
    {
        if (v.empty()) return true;
        const ValueId first = v.front();
        for (std::size_t i = 1; i < v.size(); ++i)
            if (v[i] != first) return false;
        return true;
    }

    // Detects single-layer binary slice mismatch where every lane is op(slice(A, lane_k), slice(B, lane'_k))
    // on the same two wide words (A, B) with A contiguous 0..W-1 or off..off+W-1, but B misaligned!
    void checkDepth1SliceMismatch(const std::vector<ValueId>& datas, DryRunCost& cost)
    {
        const std::size_t w = datas.size();
        if (w < 2) return;
        const auto d0 = graph_.valueDef(datas[0]);
        if (!d0) return;
        const auto k0 = graph_.opKind(d0);
        if (k0 != grh::op::bitAnd && k0 != grh::op::bitOr && k0 != grh::op::bitXor) return;
        ValueId srcA{}, srcB{};
        bool allSameSrcs = true;
        bool anyMismatch = false;
        for (std::size_t i = 0; i < w; ++i) {
            const auto d = graph_.valueDef(datas[i]);
            if (!d || graph_.opKind(d) != k0 || graph_.opOperands(d).size() != 2) {
                allSameSrcs = false;
                break;
            }
            const auto args = graph_.opOperands(d);
            auto s0 = matchBitSlice(graph_, args[0]);
            auto s1 = matchBitSlice(graph_, args[1]);
            if (!s0 || !s1) {
                allSameSrcs = false;
                break;
            }
            if (s0->src.index > s1->src.index) std::swap(s0, s1);
            if (i == 0) {
                srcA = s0->src;
                srcB = s1->src;
            } else if (s0->src != srcA || s1->src != srcB) {
                allSameSrcs = false;
                break;
            }
            if (s0->bit != s1->bit) anyMismatch = true;
        }
        if (allSameSrcs && anyMismatch && srcA != srcB) {
            cost.malformedDepth1BinarySlice = true;
        }
    }

    // Check if lanes[0..W-1] are contiguous reads of a single packed chunk Q_C.
    struct ChunkRange {
        std::size_t chunkId = 0;
        int32_t start = 0;
    };

    std::optional<ChunkRange> matchContiguousPackedRead(const std::vector<ValueId>& lanes) const noexcept
    {
        const auto it0 = readValToLoc_.find(lanes[0].index);
        if (it0 == readValToLoc_.end()) return std::nullopt;
        const std::size_t cid = it0->second.chunkId;
        const int32_t base = it0->second.lane;
        for (std::size_t k = 1; k < lanes.size(); ++k) {
            const auto it = readValToLoc_.find(lanes[k].index);
            if (it == readValToLoc_.end() || it->second.chunkId != cid || it->second.lane != base + static_cast<int32_t>(k))
                return std::nullopt;
        }
        return ChunkRange{cid, base};
    }

    // Check if lanes[0..W-1] are contiguous slices [base..base+W-1] of a single wide word X.
    struct WordSliceRange {
        ValueId src{};
        int64_t start = 0;
    };

    std::optional<WordSliceRange> matchContiguousSlice(const std::vector<ValueId>& lanes) const
    {
        const auto s0 = matchBitSlice(graph_, lanes[0]);
        if (!s0) return std::nullopt;
        for (std::size_t k = 1; k < lanes.size(); ++k) {
            const auto sk = matchBitSlice(graph_, lanes[k]);
            if (!sk || sk->src != s0->src || sk->bit != s0->bit + static_cast<int64_t>(k))
                return std::nullopt;
        }
        return WordSliceRange{s0->src, s0->bit};
    }

    bool allConstantU1(const std::vector<ValueId>& lanes, uint64_t& outMask) const
    {
        uint64_t mask = 0;
        for (std::size_t k = 0; k < lanes.size(); ++k) {
            const auto b = constantU1(graph_, lanes[k]);
            if (!b) return false;
            if (*b) mask |= (uint64_t{1} << k);
        }
        outMask = mask;
        return true;
    }

    // Align operands of commutative 2-input ops across lanes to maximize broadcasts,
    // packed-state hits, aligned slices, and structural symmetry.
    void alignCommutativeOperands(const std::vector<OperationId>& defs,
                                  std::vector<ValueId>& lhs,
                                  std::vector<ValueId>& rhs)
    {
        const std::size_t w = defs.size();
        lhs.resize(w);
        rhs.resize(w);
        // 1. Check if a common broadcast value appears in every lane.
        const auto a0 = graph_.opOperands(defs[0]);
        const ValueId cand0 = unwrapU1Assign(graph_, a0[0]);
        const ValueId cand1 = unwrapU1Assign(graph_, a0[1]);
        auto tryBroadcast = [&](ValueId common) -> bool {
            for (std::size_t k = 0; k < w; ++k) {
                const auto args = graph_.opOperands(defs[k]);
                const ValueId u0 = unwrapU1Assign(graph_, args[0]);
                const ValueId u1 = unwrapU1Assign(graph_, args[1]);
                if (u0 == common) {
                    lhs[k] = u0;
                    rhs[k] = u1;
                } else if (u1 == common) {
                    lhs[k] = u1;
                    rhs[k] = u0;
                } else {
                    return false;
                }
            }
            return true;
        };
        if (tryBroadcast(cand0)) return;
        if (cand1 != cand0 && tryBroadcast(cand1)) return;

        // 2. Check if one side hits a packed chunk consistently.
        auto loc0 = readValToLoc_.find(cand0.index);
        auto loc1 = readValToLoc_.find(cand1.index);
        if (loc0 != readValToLoc_.end() || loc1 != readValToLoc_.end()) {
            const std::size_t targetCid = (loc0 != readValToLoc_.end()) ? loc0->second.chunkId : loc1->second.chunkId;
            bool ok = true;
            for (std::size_t k = 0; k < w; ++k) {
                const auto args = graph_.opOperands(defs[k]);
                const ValueId u0 = unwrapU1Assign(graph_, args[0]);
                const ValueId u1 = unwrapU1Assign(graph_, args[1]);
                const auto l0 = readValToLoc_.find(u0.index);
                const auto l1 = readValToLoc_.find(u1.index);
                if (l0 != readValToLoc_.end() && l0->second.chunkId == targetCid) {
                    lhs[k] = u0;
                    rhs[k] = u1;
                } else if (l1 != readValToLoc_.end() && l1->second.chunkId == targetCid) {
                    lhs[k] = u1;
                    rhs[k] = u0;
                } else {
                    ok = false;
                    break;
                }
            }
            if (ok) return;
        }

        // 3. Structural signature alignment against lane 0.
        const uint64_t sig0 = hasher_.hash(cand0, 3);
        const uint64_t sig1 = hasher_.hash(cand1, 3);
        lhs[0] = cand0;
        rhs[0] = cand1;
        for (std::size_t k = 1; k < w; ++k) {
            const auto args = graph_.opOperands(defs[k]);
            const ValueId u0 = unwrapU1Assign(graph_, args[0]);
            const ValueId u1 = unwrapU1Assign(graph_, args[1]);
            if (sig0 != sig1 && hasher_.hash(u0, 3) == sig1 && hasher_.hash(u1, 3) == sig0) {
                lhs[k] = u1;
                rhs[k] = u0;
            } else {
                lhs[k] = u0;
                rhs[k] = u1;
            }
        }
    }

    // Count run-coalesced boundary leaves for dry-run cost estimation.
    std::size_t countCoalescedPackLeaves(const std::vector<ValueId>& lanes) const
    {
        const std::size_t w = lanes.size();
        std::size_t leaves = 0;
        std::size_t i = 0;
        while (i < w) {
            // Packed chunk run
            if (const auto it0 = readValToLoc_.find(lanes[i].index); it0 != readValToLoc_.end()) {
                std::size_t j = i + 1;
                while (j < w) {
                    const auto itj = readValToLoc_.find(lanes[j].index);
                    if (itj == readValToLoc_.end() || itj->second.chunkId != it0->second.chunkId ||
                        itj->second.lane != it0->second.lane + static_cast<int32_t>(j - i))
                        break;
                    ++j;
                }
                ++leaves;
                i = j;
                continue;
            }
            // SliceStatic run
            if (const auto s0 = matchBitSlice(graph_, lanes[i])) {
                std::size_t j = i + 1;
                while (j < w) {
                    const auto sj = matchBitSlice(graph_, lanes[j]);
                    if (!sj || sj->src != s0->src || sj->bit != s0->bit + static_cast<int64_t>(j - i)) break;
                    ++j;
                }
                ++leaves;
                i = j;
                continue;
            }
            // Constant run
            if (constantU1(graph_, lanes[i]).has_value()) {
                std::size_t j = i + 1;
                while (j < w && constantU1(graph_, lanes[j]).has_value()) ++j;
                ++leaves;
                i = j;
                continue;
            }
            // Broadcast run
            std::size_t j = i + 1;
            while (j < w && lanes[j] == lanes[i]) ++j;
            ++leaves;
            i = j;
        }
        return leaves;
    }

    struct OneHotEqRange {
        ValueId src{};
        uint64_t base = 0;
        bool descending = false;
        bool isNe = false;
    };

    std::optional<OneHotEqRange> matchOneHotEq(const std::vector<ValueId>& lanes) const
    {
        const std::size_t w = lanes.size();
        if (w < 4 || w > 64) return std::nullopt;
        const auto e0 = matchEqConst(graph_, lanes[0]);
        const auto e1 = matchEqConst(graph_, lanes[1]);
        if (!e0 || !e1 || e0->src != e1->src || e0->isNe != e1->isNe) return std::nullopt;

        bool descending = false;
        uint64_t base = 0;
        if (e1->val == e0->val + 1ULL) {
            descending = false;
            base = e0->val;
        } else if (e0->val == e1->val + 1ULL && e0->val + 1ULL >= w) {
            descending = true;
            base = e0->val - (w - 1ULL);
        } else {
            return std::nullopt;
        }

        const int32_t xw = graph_.valueWidth(e0->src);
        if (xw < 64) {
            const uint64_t maxVal = uint64_t{1} << xw;
            if (base > maxVal || w > maxVal - base) return std::nullopt;
        } else {
            if (base > std::numeric_limits<uint64_t>::max() - (w - 1ULL)) return std::nullopt;
        }

        for (std::size_t k = 2; k < w; ++k) {
            const auto ek = matchEqConst(graph_, lanes[k]);
            if (!ek || ek->src != e0->src || ek->isNe != e0->isNe) return std::nullopt;
            const uint64_t expected = descending ? (base + (w - 1ULL - k)) : (base + k);
            if (ek->val != expected) return std::nullopt;
        }
        return OneHotEqRange{e0->src, base, descending, e0->isNe};
    }

    ValueId emitOneHotEq(const OneHotEqRange& oh, int32_t w, OperationId origin)
    {
        ValueId shiftAmt = oh.src;
        if (oh.base != 0) {
            const int32_t xw = graph_.valueWidth(oh.src);
            const ValueId baseConst = makeConst(xw, oh.base, origin);
            shiftAmt = makeWordOp(grh::op::sub, xw, {oh.src, baseConst}, origin);
        }
        ValueId res{};
        if (!oh.descending) {
            const ValueId one = makeConst(w, 1ULL, origin);
            res = makeWordOp(grh::op::shl, w, {one, shiftAmt}, origin);
        } else {
            const ValueId msb = makeConst(w, uint64_t{1} << (w - 1), origin);
            res = makeWordOp(grh::op::lShr, w, {msb, shiftAmt}, origin);
        }
        if (oh.isNe) {
            res = makeWordOp(grh::op::bitNot, w, {res}, origin);
        }
        ++statsOneHot_;
        return res;
    }

    std::size_t countOwnedLanes(const std::vector<ValueId>& lanes) const noexcept
    {
        std::size_t cnt = 0;
        for (const auto v : lanes) {
            if (exclusivelyOwned_.contains(v.index)) ++cnt;
        }
        return cnt;
    }

    PlanResult planTuple(const std::vector<ValueId>& rawLanes, unsigned depth)
    {
        const std::size_t w = rawLanes.size();
        std::vector<ValueId> lanes(w);
        for (std::size_t k = 0; k < w; ++k) lanes[k] = unwrapU1Assign(graph_, rawLanes[k]);

        if (const auto it = planCache_.find(lanes); it != planCache_.end()) return it->second;

        // Guard against any theoretical cycle (combinational graphs are acyclic).
        planCache_.emplace(lanes, PlanResult{1e9, 0.0, false, 0, 1, w, 0, 0, 0});
        const PlanResult res = planTupleImpl(lanes, depth);
        planCache_[lanes] = res;
        return res;
    }

    PlanResult planTupleImpl(const std::vector<ValueId>& lanes, unsigned depth)
    {
        const std::size_t w = lanes.size();

        uint64_t cmask = 0;
        if (allConstantU1(lanes, cmask)) {
            return {0.5, 0.0, false, 0, 1, 0, 0, 0, 0};
        }
        if (allIdentical(lanes)) {
            return {1.0, 0.0, false, 0, 1, 0, 0, 0, 0};
        }
        if (matchContiguousPackedRead(lanes)) {
            return {0.5, static_cast<double>(w), false, w, 0, 0, 0, 1, 0};
        }
        if (matchContiguousSlice(lanes)) {
            const std::size_t dead = countOwnedLanes(lanes);
            return {1.0, static_cast<double>(dead), false, dead, 1, 0, 1, 0, 0};
        }
        if (const auto oh = matchOneHotEq(lanes)) {
            const std::size_t dead = countOwnedLanes(lanes);
            const std::size_t wOps = 1 + (oh->base != 0 ? 1 : 0) + (oh->isNe ? 1 : 0);
            return {1.5 * static_cast<double>(wOps), 1.5 * static_cast<double>(dead), false,
                    dead, wOps, 0, 0, 0, 1};
        }

        const std::size_t packLeaves = countCoalescedPackLeaves(lanes);
        const double leafPackCost = packLeafWeight_ * static_cast<double>(packLeaves) + 1.0;
        const PlanResult leafPlan{leafPackCost, 0.0, false, 0, 1, packLeaves, 0, 0, 0};

        if (depth >= maxDepth_) return leafPlan;

        std::vector<OperationId> defs(w);
        for (std::size_t k = 0; k < w; ++k) {
            defs[k] = graph_.valueDef(lanes[k]);
            if (!defs[k] || !isU1(graph_, lanes[k])) return leafPlan;
        }
        const auto kind = graph_.opKind(defs[0]);
        for (std::size_t k = 1; k < w; ++k) {
            if (graph_.opKind(defs[k]) != kind) return leafPlan;
        }

        const std::size_t deadHere = countOwnedLanes(lanes);
        const double ownFrac = static_cast<double>(deadHere) / static_cast<double>(w);

        if ((kind == grh::op::bitNot || kind == grh::op::logicNot) &&
            std::ranges::all_of(defs, [&](OperationId d) {
                return graph_.opOperands(d).size() == 1 && isU1(graph_, graph_.opOperands(d)[0]);
            })) {
            std::vector<ValueId> child(w);
            for (std::size_t k = 0; k < w; ++k) child[k] = unwrapU1Assign(graph_, graph_.opOperands(defs[k])[0]);
            const auto pc = planTuple(child, depth + 1);
            const double subScalar = 1.2 * static_cast<double>(deadHere) + ownFrac * pc.scalarCost;
            const double stopCost = leafPackCost + subScalar;
            const double recCost = 1.5 + pc.vecCost;
            if (!optCut_ || recCost < stopCost) {
                return {recCost, subScalar, true, deadHere + pc.deadSaved, 1 + pc.wordOps, pc.packLeaves,
                        pc.alignedSliceHits, pc.packedReadHits, pc.oneHotHits};
            }
            return {stopCost, subScalar, false, 0, 1, packLeaves, 0, 0, 0};
        }

        const bool isBinBool = (kind == grh::op::bitAnd || kind == grh::op::bitOr || kind == grh::op::bitXor ||
                                kind == grh::op::bitXnor || kind == grh::op::logicAnd || kind == grh::op::logicOr ||
                                kind == grh::op::eq || kind == grh::op::ne);
        if (isBinBool && std::ranges::all_of(defs, [&](OperationId d) {
                const auto a = graph_.opOperands(d);
                return a.size() == 2 && isU1(graph_, a[0]) && isU1(graph_, a[1]);
            })) {
            std::vector<ValueId> lhs, rhs;
            alignCommutativeOperands(defs, lhs, rhs);
            const auto pl = planTuple(lhs, depth + 1);
            const auto pr = planTuple(rhs, depth + 1);
            const std::size_t wOps = (kind == grh::op::eq || kind == grh::op::bitXnor) ? 2 : 1;
            const double subScalar = 1.25 * static_cast<double>(deadHere) + ownFrac * (pl.scalarCost + pr.scalarCost);
            const double stopCost = leafPackCost + subScalar;
            const double recCost = 1.5 * static_cast<double>(wOps) + pl.vecCost + pr.vecCost;
            if (!optCut_ || recCost < stopCost) {
                return {recCost, subScalar, true, deadHere + pl.deadSaved + pr.deadSaved,
                        wOps + pl.wordOps + pr.wordOps, pl.packLeaves + pr.packLeaves,
                        pl.alignedSliceHits + pr.alignedSliceHits, pl.packedReadHits + pr.packedReadHits,
                        pl.oneHotHits + pr.oneHotHits};
            }
            return {stopCost, subScalar, false, 0, 1, packLeaves, 0, 0, 0};
        }

        if (kind == grh::op::mux && std::ranges::all_of(defs, [&](OperationId d) {
                const auto a = graph_.opOperands(d);
                return a.size() == 3 && isU1(graph_, a[0]) && isU1(graph_, a[1]) && isU1(graph_, a[2]);
            })) {
            std::vector<ValueId> sels(w), ts(w), fs(w);
            for (std::size_t k = 0; k < w; ++k) {
                const auto a = graph_.opOperands(defs[k]);
                sels[k] = unwrapU1Assign(graph_, a[0]);
                ts[k] = unwrapU1Assign(graph_, a[1]);
                fs[k] = unwrapU1Assign(graph_, a[2]);
            }
            if (allIdentical(sels)) {
                const auto pt = planTuple(ts, depth + 1);
                const auto pf = planTuple(fs, depth + 1);
                const double subScalar =
                    1.5 * static_cast<double>(deadHere) + ownFrac * (pt.scalarCost + pf.scalarCost);
                const double stopCost = leafPackCost + subScalar;
                const double recCost = 1.5 + pt.vecCost + pf.vecCost;
                if (!optCut_ || recCost < stopCost) {
                    return {recCost, subScalar, true, deadHere + pt.deadSaved + pf.deadSaved,
                            1 + pt.wordOps + pf.wordOps, pt.packLeaves + pf.packLeaves,
                            pt.alignedSliceHits + pf.alignedSliceHits, pt.packedReadHits + pf.packedReadHits,
                            pt.oneHotHits + pf.oneHotHits};
                }
                return {stopCost, subScalar, false, 0, 1, packLeaves, 0, 0, 0};
            }
            uint64_t tm = 0, fm = 0;
            const bool tConst = allConstantU1(ts, tm);
            const bool fConst = allConstantU1(fs, fm);
            const uint64_t all1 = (w == 64) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1ULL);
            const auto ps = planTuple(sels, depth + 1);
            if ((tConst && (tm == all1 || tm == 0)) || (fConst && (fm == 0 || fm == all1))) {
                const bool useT = fConst && (fm == 0 || fm == all1);
                const std::size_t wOps = ((tConst && tm == 0) || (fConst && fm == all1)) ? 2 : 1;
                const auto po = planTuple(useT ? ts : fs, depth + 1);
                const double subScalar =
                    1.5 * static_cast<double>(deadHere) + ownFrac * (ps.scalarCost + po.scalarCost);
                const double stopCost = leafPackCost + subScalar;
                const double recCost = 1.5 * static_cast<double>(wOps) + ps.vecCost + po.vecCost;
                if (!optCut_ || recCost < stopCost) {
                    return {recCost, subScalar, true, deadHere + ps.deadSaved + po.deadSaved,
                            wOps + ps.wordOps + po.wordOps, ps.packLeaves + po.packLeaves,
                            ps.alignedSliceHits + po.alignedSliceHits, ps.packedReadHits + po.packedReadHits,
                            ps.oneHotHits + po.oneHotHits};
                }
                return {stopCost, subScalar, false, 0, 1, packLeaves, 0, 0, 0};
            }
            const auto pt = planTuple(ts, depth + 1);
            const auto pf = planTuple(fs, depth + 1);
            const double subScalar =
                1.6 * static_cast<double>(deadHere) + ownFrac * (ps.scalarCost + pt.scalarCost + pf.scalarCost);
            const double stopCost = leafPackCost + subScalar;
            const double recCost = 6.0 + ps.vecCost + pt.vecCost + pf.vecCost;
            if (!optCut_ || recCost < stopCost) {
                return {recCost, subScalar, true, deadHere + ps.deadSaved + pt.deadSaved + pf.deadSaved,
                        4 + ps.wordOps + pt.wordOps + pf.wordOps,
                        ps.packLeaves + pt.packLeaves + pf.packLeaves,
                        ps.alignedSliceHits + pt.alignedSliceHits + pf.alignedSliceHits,
                        ps.packedReadHits + pt.packedReadHits + pf.packedReadHits,
                        ps.oneHotHits + pt.oneHotHits + pf.oneHotHits};
            }
            return {stopCost, subScalar, false, 0, 1, packLeaves, 0, 0, 0};
        }

        return leafPlan;
    }

    ValueId makeConst(int32_t width, uint64_t value, OperationId origin)
    {
        if (width < 64) value &= (uint64_t{1} << width) - 1ULL;
        const std::pair<int32_t, uint64_t> key{width, value};
        if (const auto it = constCache_.find(key); it != constCache_.end()) return it->second;
        const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
        const auto res = graph_.createTemporaryValue(type);
        const auto op = graph_.createTemporaryOperation(grh::op::constant);
        graph_.addResult(op, res);
        graph_.setAttr(op, "constValue", makeHexLiteral(width, value));
        copyMeta(graph_, op, origin);
        constCache_.emplace(key, res);
        ++statsWordOps_;
        return res;
    }

    ValueId makeReplicate(ValueId bitVal, int32_t width, OperationId origin)
    {
        if (width == 1) return bitVal;
        const std::pair<uint32_t, int32_t> key{bitVal.index, width};
        if (const auto it = repCache_.find(key); it != repCache_.end()) return it->second;
        const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
        const auto res = graph_.createTemporaryValue(type);
        const auto op = graph_.createTemporaryOperation(grh::op::replicate);
        graph_.addOperand(op, bitVal);
        graph_.addResult(op, res);
        graph_.setAttr(op, "rep", static_cast<int64_t>(width));
        copyMeta(graph_, op, origin);
        repCache_.emplace(key, res);
        ++statsWordOps_;
        return res;
    }

    ValueId makeSlice(ValueId src, int64_t lo, int64_t hi, OperationId origin)
    {
        const int32_t w = static_cast<int32_t>(hi - lo + 1);
        if (lo == 0 && graph_.valueWidth(src) == w && !graph_.valueSigned(src) &&
            graph_.valueShape(src).empty() && graph_.valueDomain(src) == LogicDomain::TwoState) {
            return src;
        }
        const std::tuple<uint32_t, int64_t, int64_t> key{src.index, lo, hi};
        if (const auto it = sliceCache_.find(key); it != sliceCache_.end()) return it->second;
        const LogicalType type{ValueType::Logic, w, false, LogicDomain::TwoState, {}};
        const auto res = graph_.createTemporaryValue(type);
        const auto op = graph_.createTemporaryOperation(grh::op::sliceStatic);
        graph_.addOperand(op, src);
        graph_.addResult(op, res);
        graph_.setAttr(op, "sliceStart", lo);
        graph_.setAttr(op, "sliceEnd", hi);
        copyMeta(graph_, op, origin);
        sliceCache_.emplace(key, res);
        ++statsWordOps_;
        return res;
    }

    ValueId makeWordOp(OperationKind kind, int32_t width, std::initializer_list<ValueId> ops, OperationId origin)
    {
        const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
        const auto res = graph_.createTemporaryValue(type);
        const auto op = graph_.createTemporaryOperation(kind);
        for (const auto a : ops) graph_.addOperand(op, a);
        graph_.addResult(op, res);
        copyMeta(graph_, op, origin);
        ++statsWordOps_;
        return res;
    }

    ValueId emitRunCoalescedPack(const std::vector<ValueId>& lanes, OperationId origin)
    {
        const std::size_t w = lanes.size();
        std::vector<ValueId> parts;
        parts.reserve(w);
        std::size_t i = 0;
        while (i < w) {
            // 1. Contiguous run from a packed chunk Q_C.
            if (const auto it0 = readValToLoc_.find(lanes[i].index); it0 != readValToLoc_.end()) {
                std::size_t j = i + 1;
                while (j < w) {
                    const auto itj = readValToLoc_.find(lanes[j].index);
                    if (itj == readValToLoc_.end() || itj->second.chunkId != it0->second.chunkId ||
                        itj->second.lane != it0->second.lane + static_cast<int32_t>(j - i))
                        break;
                    ++j;
                }
                const auto& srcChunk = chunks_[it0->second.chunkId];
                const int64_t lo = it0->second.lane;
                const int64_t hi = lo + static_cast<int64_t>(j - i) - 1;
                parts.push_back(makeSlice(srcChunk.packedRead, lo, hi, origin));
                i = j;
                continue;
            }
            // 2. Contiguous sliceStatic run from any wide scalar value X.
            if (const auto s0 = matchBitSlice(graph_, lanes[i])) {
                std::size_t j = i + 1;
                while (j < w) {
                    const auto sj = matchBitSlice(graph_, lanes[j]);
                    if (!sj || sj->src != s0->src || sj->bit != s0->bit + static_cast<int64_t>(j - i)) break;
                    ++j;
                }
                if (j - i >= 2) {
                    parts.push_back(makeSlice(s0->src, s0->bit, s0->bit + static_cast<int64_t>(j - i) - 1, origin));
                    i = j;
                    continue;
                }
            }
            // 3. Contiguous run of 1-bit constants.
            if (const auto b0 = constantU1(graph_, lanes[i])) {
                uint64_t val = *b0;
                std::size_t j = i + 1;
                while (j < w) {
                    const auto bj = constantU1(graph_, lanes[j]);
                    if (!bj) break;
                    if (*bj) val |= (uint64_t{1} << (j - i));
                    ++j;
                }
                parts.push_back(makeConst(static_cast<int32_t>(j - i), val, origin));
                i = j;
                continue;
            }
            // 4. Contiguous run of identical scalar 1-bit values.
            std::size_t j = i + 1;
            while (j < w && lanes[j] == lanes[i]) ++j;
            if (j - i >= 2) {
                parts.push_back(makeReplicate(lanes[i], static_cast<int32_t>(j - i), origin));
            } else {
                parts.push_back(lanes[i]);
            }
            i = j;
        }
        if (parts.size() == 1) return parts[0];
        const LogicalType type{ValueType::Logic, static_cast<int32_t>(w), false, LogicDomain::TwoState, {}};
        const auto res = graph_.createTemporaryValue(type);
        const auto op = graph_.createTemporaryOperation(sim::op::bitpack);
        for (const auto p : parts) graph_.addOperand(op, p);
        graph_.addResult(op, res);
        copyMeta(graph_, op, origin);
        ++statsPackOps_;
        statsPackLeaves_ += parts.size();
        for (const auto p : parts) {
            if (isU1(graph_, p)) {
                if (const auto d = graph_.valueDef(p)) ++boundaryKinds_[graph_.opKind(d)];
            }
        }
        return res;
    }

    void recordCollapsed(const std::vector<ValueId>& lanes) noexcept
    {
        statsCollapsedLogic_ += lanes.size();
        for (const auto v : lanes) {
            if (graph_.valueUsers(v).size() <= 1 && !graph_.valueIsOutput(v)) ++statsSingleUser_;
            else ++statsMultiUser_;
        }
    }

    ValueId emitTupleImpl(const std::vector<ValueId>& lanes, OperationId origin, unsigned depth)
    {
        const int32_t w = static_cast<int32_t>(lanes.size());

        uint64_t cmask = 0;
        if (allConstantU1(lanes, cmask)) return makeConst(w, cmask, origin);
        if (allIdentical(lanes)) return makeReplicate(lanes[0], w, origin);
        if (const auto cr = matchContiguousPackedRead(lanes)) {
            const auto& srcChunk = chunks_[cr->chunkId];
            return makeSlice(srcChunk.packedRead, cr->start, cr->start + w - 1, origin);
        }
        if (const auto sr = matchContiguousSlice(lanes)) {
            recordCollapsed(lanes);
            return makeSlice(sr->src, sr->start, sr->start + w - 1, origin);
        }
        if (const auto oh = matchOneHotEq(lanes)) {
            recordCollapsed(lanes);
            return emitOneHotEq(*oh, w, origin);
        }
        if (depth >= maxDepth_) return emitRunCoalescedPack(lanes, origin);
        if (optCut_ && !planTuple(lanes, depth).recurse) return emitRunCoalescedPack(lanes, origin);

        std::vector<OperationId> defs(static_cast<std::size_t>(w));
        for (std::size_t k = 0; k < lanes.size(); ++k) {
            defs[k] = graph_.valueDef(lanes[k]);
            if (!defs[k] || !isU1(graph_, lanes[k])) return emitRunCoalescedPack(lanes, origin);
        }
        const auto kind = graph_.opKind(defs[0]);
        for (std::size_t k = 1; k < lanes.size(); ++k) {
            if (graph_.opKind(defs[k]) != kind) return emitRunCoalescedPack(lanes, origin);
        }

        // Unary 1-bit bitwise / logical NOT
        if ((kind == grh::op::bitNot || kind == grh::op::logicNot) &&
            std::ranges::all_of(defs, [&](OperationId d) {
                return graph_.opOperands(d).size() == 1 && isU1(graph_, graph_.opOperands(d)[0]);
            })) {
            std::vector<ValueId> child(lanes.size());
            for (std::size_t k = 0; k < lanes.size(); ++k) child[k] = unwrapU1Assign(graph_, graph_.opOperands(defs[k])[0]);
            recordCollapsed(lanes);
            const ValueId v = emitTuple(child, defs[0], depth + 1);
            return makeWordOp(grh::op::bitNot, w, {v}, defs[0]);
        }

        // Binary 1-bit bitwise / logical / 1-bit eq & ne
        const bool isBinBool = (kind == grh::op::bitAnd || kind == grh::op::bitOr || kind == grh::op::bitXor ||
                                kind == grh::op::bitXnor || kind == grh::op::logicAnd || kind == grh::op::logicOr ||
                                kind == grh::op::eq || kind == grh::op::ne);
        if (isBinBool && std::ranges::all_of(defs, [&](OperationId d) {
                const auto a = graph_.opOperands(d);
                return a.size() == 2 && isU1(graph_, a[0]) && isU1(graph_, a[1]);
            })) {
            std::vector<ValueId> lhs, rhs;
            alignCommutativeOperands(defs, lhs, rhs);
            recordCollapsed(lanes);
            const ValueId vl = emitTuple(lhs, defs[0], depth + 1);
            const ValueId vr = emitTuple(rhs, defs[0], depth + 1);
            if (kind == grh::op::bitAnd || kind == grh::op::logicAnd)
                return makeWordOp(grh::op::bitAnd, w, {vl, vr}, defs[0]);
            if (kind == grh::op::bitOr || kind == grh::op::logicOr)
                return makeWordOp(grh::op::bitOr, w, {vl, vr}, defs[0]);
            if (kind == grh::op::bitXor || kind == grh::op::ne)
                return makeWordOp(grh::op::bitXor, w, {vl, vr}, defs[0]);
            // eq / bitXnor on 1-bit lanes -> ~(vl ^ vr)
            const ValueId x = makeWordOp(grh::op::bitXor, w, {vl, vr}, defs[0]);
            return makeWordOp(grh::op::bitNot, w, {x}, defs[0]);
        }

        // Ternary 1-bit mux: uniform-scalar select OR per-lane masked bitwise select!
        if (kind == grh::op::mux && std::ranges::all_of(defs, [&](OperationId d) {
                const auto a = graph_.opOperands(d);
                return a.size() == 3 && isU1(graph_, a[0]) && isU1(graph_, a[1]) && isU1(graph_, a[2]);
            })) {
            std::vector<ValueId> sels(lanes.size()), ts(lanes.size()), fs(lanes.size());
            for (std::size_t k = 0; k < lanes.size(); ++k) {
                const auto a = graph_.opOperands(defs[k]);
                sels[k] = unwrapU1Assign(graph_, a[0]);
                ts[k] = unwrapU1Assign(graph_, a[1]);
                fs[k] = unwrapU1Assign(graph_, a[2]);
            }
            recordCollapsed(lanes);
            if (allIdentical(sels)) {
                const ValueId vt = emitTuple(ts, defs[0], depth + 1);
                const ValueId vf = emitTuple(fs, defs[0], depth + 1);
                return makeWordOp(grh::op::mux, w, {sels[0], vt, vf}, defs[0]);
            }
            const uint64_t all1 = (w == 64) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1ULL);
            uint64_t tm = 0, fm = 0;
            const bool tConst = allConstantU1(ts, tm);
            const bool fConst = allConstantU1(fs, fm);
            const ValueId vs = emitTuple(sels, defs[0], depth + 1);
            if (tConst && tm == all1) {
                const ValueId vf = emitTuple(fs, defs[0], depth + 1);
                return makeWordOp(grh::op::bitOr, w, {vs, vf}, defs[0]);
            }
            if (tConst && tm == 0) {
                const ValueId vf = emitTuple(fs, defs[0], depth + 1);
                const ValueId ns = makeWordOp(grh::op::bitNot, w, {vs}, defs[0]);
                return makeWordOp(grh::op::bitAnd, w, {ns, vf}, defs[0]);
            }
            if (fConst && fm == 0) {
                const ValueId vt = emitTuple(ts, defs[0], depth + 1);
                return makeWordOp(grh::op::bitAnd, w, {vs, vt}, defs[0]);
            }
            if (fConst && fm == all1) {
                const ValueId vt = emitTuple(ts, defs[0], depth + 1);
                const ValueId ns = makeWordOp(grh::op::bitNot, w, {vs}, defs[0]);
                return makeWordOp(grh::op::bitOr, w, {ns, vt}, defs[0]);
            }
            const ValueId vt = emitTuple(ts, defs[0], depth + 1);
            const ValueId vf = emitTuple(fs, defs[0], depth + 1);
            const ValueId ns = makeWordOp(grh::op::bitNot, w, {vs}, defs[0]);
            const ValueId tArm = makeWordOp(grh::op::bitAnd, w, {vs, vt}, defs[0]);
            const ValueId fArm = makeWordOp(grh::op::bitAnd, w, {ns, vf}, defs[0]);
            return makeWordOp(grh::op::bitOr, w, {tArm, fArm}, defs[0]);
        }

        return emitRunCoalescedPack(lanes, origin);
    }

    Graph& graph_;
    StructHasher& hasher_;
    const std::unordered_map<uint32_t, PackedLaneLoc>& readValToLoc_;
    const std::vector<ChunkPlan>& chunks_;
    const std::unordered_set<uint32_t>& exclusivelyOwned_;
    unsigned maxDepth_;
    bool optCut_ = true;
    double packLeafWeight_ = 2.6;

    std::unordered_map<std::vector<ValueId>, PlanResult, TupleHash> planCache_;
    std::unordered_map<std::vector<ValueId>, ValueId, TupleHash> cache_;
    std::map<std::pair<int32_t, uint64_t>, ValueId> constCache_;
    std::map<std::pair<uint32_t, int32_t>, ValueId> repCache_;
    std::map<std::tuple<uint32_t, int64_t, int64_t>, ValueId> sliceCache_;

    std::size_t statsWordOps_ = 0;
    std::size_t statsPackOps_ = 0;
    std::size_t statsPackLeaves_ = 0;
    std::size_t statsCollapsedLogic_ = 0;
    std::size_t statsSingleUser_ = 0;
    std::size_t statsMultiUser_ = 0;
    std::size_t statsOneHot_ = 0;
    std::map<OperationKind, std::size_t> boundaryKinds_;
};

// Forward read-user collapsing:
//   1. Replace concat / bitpack of contiguous packed-chunk lanes directly with Q_read or sliceStatic(Q_read, lo, hi).
//   2. Replace pure associative bitOr / bitAnd / bitXor trees over >= 8 leaves of a single packed chunk Q_read
//      with reduceOr / reduceAnd / reduceXor (masked when partial).
std::size_t collapseForwardReadUsers(
    Graph& graph,
    const std::unordered_map<uint32_t, PackedLaneLoc>& readValToLoc,
    const std::vector<ChunkPlan>& chunks,
    std::vector<ValueId>& dead,
    std::unordered_set<uint32_t>* dryConsumers = nullptr)
{
    // Use the emission matcher for pricing too. Credit only consumers inside
    // the matched tree. A second scalar use of the same read still needs a slice.
    auto recordTree = [&](OperationId root) {
        std::vector<OperationId> stack{root};
        while (!stack.empty()) {
            const auto op = stack.back();
            stack.pop_back();
            if (!dryConsumers->insert(op.index).second) continue;
            for (const auto arg : graph.opOperands(op)) {
                if (readValToLoc.contains(arg.index) || graph.valueUsers(arg).size() != 1 ||
                    graph.valueIsOutput(arg) || graph.valueIsInout(arg)) continue;
                if (const auto def = graph.valueDef(arg)) stack.push_back(def);
            }
        }
    };
    std::size_t collapsed = 0;
    const auto opsSnapshot = std::vector<OperationId>(graph.operations().begin(), graph.operations().end());

    auto makeConstWord = [&](int32_t width, uint64_t value, OperationId origin) -> ValueId {
        if (width < 64) value &= (uint64_t{1} << width) - 1ULL;
        const LogicalType ty{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
        const auto res = graph.createTemporaryValue(ty);
        const auto op = graph.createTemporaryOperation(grh::op::constant);
        graph.addResult(op, res);
        graph.setAttr(op, "constValue", makeHexLiteral(width, value));
        copyMeta(graph, op, origin);
        return res;
    };

    // Helper: flatten nested single-user concat / bitpack trees into an LSB-first vector of 1-bit values (max 64 bits).
    auto collectPackTreeBits = [&](ValueId root, std::vector<ValueId>& bits, std::size_t& treeOps) -> bool {
        bits.clear();
        treeOps = 0;
        const int32_t totalW = graph.valueWidth(root);
        if (totalW < 4 || totalW > 64) return false;
        std::vector<ValueId> stack{root};
        // Traverse MSB-to-LSB so reversing gives LSB-first, or push children in order to emit LSB-first directly.
        while (!stack.empty()) {
            const ValueId cur = stack.back();
            stack.pop_back();
            if (!isTwoStateScalarLogic(graph, cur) || graph.valueSigned(cur)) return false;
            const int32_t cw = graph.valueWidth(cur);
            if (cw == 1) {
                bits.push_back(unwrapU1Assign(graph, cur));
                if (bits.size() > 64) return false;
                continue;
            }
            const auto def = graph.valueDef(cur);
            if (!def) return false;
            const auto dk = graph.opKind(def);
            if (dk != grh::op::concat && dk != sim::op::bitpack) return false;
            if (cur != root && (graph.valueUsers(cur).size() != 1 || graph.valueIsOutput(cur))) return false;
            ++treeOps;
            if (treeOps > 128) return false;
            const auto a = graph.opOperands(def);
            if (dk == grh::op::concat) {
                // concat is MSB-first (a[0] = MSB, a.back() = LSB). Push a[0] first so a.back() pops first (LSB-first)!
                for (std::size_t i = 0; i < a.size(); ++i) stack.push_back(a[i]);
            } else {
                // bitpack is LSB-first (a[0] = LSB, a.back() = MSB). Push in reverse so a[0] pops first!
                for (std::size_t i = a.size(); i-- > 0;) stack.push_back(a[i]);
            }
        }
        return static_cast<int32_t>(bits.size()) == totalW;
    };

    // Match either direct packed lane `r_k` or inverted `bitNot(r_k)` / `logicNot(r_k)`.
    auto matchPackedBit = [&](ValueId v, PackedLaneLoc& loc, bool& inverted) -> bool {
        v = unwrapU1Assign(graph, v);
        if (const auto it = readValToLoc.find(v.index); it != readValToLoc.end()) {
            loc = it->second;
            inverted = false;
            return true;
        }
        const auto def = graph.valueDef(v);
        if (!def) return false;
        const auto k = graph.opKind(def);
        if ((k == grh::op::bitNot || k == grh::op::logicNot) && graph.opOperands(def).size() == 1) {
            const ValueId inner = unwrapU1Assign(graph, graph.opOperands(def)[0]);
            if (const auto it = readValToLoc.find(inner.index); it != readValToLoc.end()) {
                loc = it->second;
                inverted = true;
                return true;
            }
        }
        return false;
    };

    // 1. Direct & nested-tree concat / bitpack identity & subrange elimination (including uniform-inverted).
    std::vector<ValueId> flatBits;
    flatBits.reserve(64);
    for (const auto op : opsSnapshot) {
        const auto kind = graph.opKind(op);
        if (kind != grh::op::concat && kind != sim::op::bitpack) continue;
        const auto results = graph.opResults(op);
        if (results.size() != 1) continue;
        const ValueId out = results[0];
        if (!isTwoStateScalarLogic(graph, out) || graph.valueSigned(out)) continue;
        const int32_t outW = graph.valueWidth(out);
        if (outW < 4 || outW > 64) continue;
        // Skip interior nodes of a larger concat/bitpack tree (handle at the maximal tree root).
        if (graph.valueUsers(out).size() == 1 && !graph.valueIsOutput(out)) {
            const auto pk = graph.opKind(graph.valueUsers(out).front().operation);
            if ((pk == grh::op::concat || pk == sim::op::bitpack) &&
                graph.valueWidth(graph.opResults(graph.valueUsers(out).front().operation).front()) <= 64) {
                continue;
            }
        }

        std::size_t treeOps = 0;
        if (!collectPackTreeBits(out, flatBits, treeOps)) continue;

        PackedLaneLoc loc0{};
        bool inv0 = false;
        if (!matchPackedBit(flatBits[0], loc0, inv0)) continue;
        const std::size_t cid = loc0.chunkId;
        const int32_t base = loc0.lane;
        bool contiguous = true;
        for (std::size_t bit = 1; bit < flatBits.size(); ++bit) {
            PackedLaneLoc lk{};
            bool invk = false;
            if (!matchPackedBit(flatBits[bit], lk, invk) || lk.chunkId != cid ||
                lk.lane != base + static_cast<int32_t>(bit) || invk != inv0) {
                contiguous = false;
                break;
            }
        }
        if (!contiguous) continue;
        if (dryConsumers) { recordTree(op); continue; }

        const auto& chunk = chunks[cid];
        ValueId repl = chunk.packedRead;
        if (base != 0 || outW != chunk.width) {
            const LogicalType ty{ValueType::Logic, outW, false, LogicDomain::TwoState, {}};
            const auto sv = graph.createTemporaryValue(ty);
            const auto sop = graph.createTemporaryOperation(grh::op::sliceStatic);
            graph.addOperand(sop, chunk.packedRead);
            graph.addResult(sop, sv);
            graph.setAttr(sop, "sliceStart", static_cast<int64_t>(base));
            graph.setAttr(sop, "sliceEnd", static_cast<int64_t>(base + static_cast<int64_t>(outW) - 1));
            copyMeta(graph, sop, op);
            repl = sv;
        }
        if (inv0) {
            const LogicalType ty{ValueType::Logic, outW, false, LogicDomain::TwoState, {}};
            const auto nv = graph.createTemporaryValue(ty);
            const auto nop = graph.createTemporaryOperation(grh::op::bitNot);
            graph.addOperand(nop, repl);
            graph.addResult(nop, nv);
            copyMeta(graph, nop, op);
            repl = nv;
        }
        graph.replaceAllUses(out, repl);
        if (graph.valueIsOutput(out)) {
            graph.replaceOperands(op, std::span(&repl, 1));
            graph.setOpKind(op, grh::op::assign);
        } else {
            dead.push_back(out);
        }
        collapsed += treeOps;
    }

    // 2. Associative bitOr / bitAnd / bitXor reduction trees over >= 8 leaves of a single chunk
    //    (supporting both direct `r_k` and inverted `~r_k` leaves!).
    for (const auto op : opsSnapshot) {
        const auto kind = graph.opKind(op);
        if (kind != grh::op::bitOr && kind != grh::op::bitAnd && kind != grh::op::bitXor) continue;
        const auto results = graph.opResults(op);
        if (results.size() != 1) continue;
        const ValueId rootVal = results[0];
        if (!isU1(graph, rootVal) || (graph.valueUsers(rootVal).empty() && !graph.valueIsOutput(rootVal))) continue;
        // Skip interior nodes of a larger same-kind tree (handle at the tree root).
        if (graph.valueUsers(rootVal).size() == 1 &&
            graph.opKind(graph.valueUsers(rootVal).front().operation) == kind &&
            !graph.valueIsOutput(rootVal)) {
            continue;
        }

        std::optional<std::size_t> cid;
        uint64_t posMask = 0;
        uint64_t negMask = 0;
        bool xorFlip = false;
        std::size_t leafCount = 0;
        std::size_t internalOps = 0;
        bool ok = true;
        std::vector<ValueId> stack{rootVal};
        std::unordered_set<uint32_t> visitedOps;

        while (!stack.empty() && ok) {
            const ValueId cur = unwrapU1Assign(graph, stack.back());
            stack.pop_back();
            PackedLaneLoc loc{};
            bool inv = false;
            if (matchPackedBit(cur, loc, inv)) {
                if (!cid) {
                    cid = loc.chunkId;
                } else if (*cid != loc.chunkId) {
                    ok = false;
                    break;
                }
                const uint64_t bit = uint64_t{1} << loc.lane;
                if (kind == grh::op::bitXor) {
                    posMask ^= bit;
                    if (inv) xorFlip = !xorFlip;
                } else if (inv) {
                    negMask |= bit;
                } else {
                    posMask |= bit;
                }
                ++leafCount;
                continue;
            }
            const auto def = graph.valueDef(cur);
            if (!def || graph.opKind(def) != kind || graph.opOperands(def).size() != 2) {
                ok = false;
                break;
            }
            if (def != op && (graph.valueUsers(cur).size() != 1 || graph.valueIsOutput(cur))) {
                ok = false;
                break;
            }
            if (!visitedOps.insert(def.index).second) {
                if (kind == grh::op::bitXor) {
                    ok = false;
                    break;
                }
                continue;
            }
            ++internalOps;
            if (internalOps > 128) {
                ok = false;
                break;
            }
            const auto args = graph.opOperands(def);
            stack.push_back(args[0]);
            stack.push_back(args[1]);
        }

        if (!ok || !cid || internalOps < 7 || leafCount < 8) continue;
        if (dryConsumers) { recordTree(op); continue; }

        const auto& chunk = chunks[*cid];
        const uint64_t allBits = (chunk.width == 64) ? ~uint64_t{0} : ((uint64_t{1} << chunk.width) - 1ULL);
        const LogicalType u1Type{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
        const LogicalType wordType{ValueType::Logic, chunk.width, false, LogicDomain::TwoState, {}};

        auto makeBinWord = [&](OperationKind k, ValueId a, ValueId b) -> ValueId {
            const auto r = graph.createTemporaryValue(wordType);
            const auto o = graph.createTemporaryOperation(k);
            graph.addOperand(o, a);
            graph.addOperand(o, b);
            graph.addResult(o, r);
            copyMeta(graph, o, op);
            return r;
        };
        auto makeNot = [&](ValueId a, const LogicalType& ty) -> ValueId {
            const auto r = graph.createTemporaryValue(ty);
            const auto o = graph.createTemporaryOperation(grh::op::bitNot);
            graph.addOperand(o, a);
            graph.addResult(o, r);
            copyMeta(graph, o, op);
            return r;
        };
        auto makeRed = [&](OperationKind rk, ValueId wIn) -> ValueId {
            const auto r = graph.createTemporaryValue(u1Type);
            const auto o = graph.createTemporaryOperation(rk);
            graph.addOperand(o, wIn);
            graph.addResult(o, r);
            copyMeta(graph, o, op);
            return r;
        };

        ValueId reduced{};
        if (kind == grh::op::bitXor) {
            if (posMask == 0) {
                reduced = makeConstWord(1, xorFlip ? 1 : 0, op);
            } else {
                ValueId wIn = (posMask == allBits)
                    ? chunk.packedRead
                    : makeBinWord(grh::op::bitAnd, chunk.packedRead, makeConstWord(chunk.width, posMask, op));
                reduced = makeRed(grh::op::reduceXor, wIn);
                if (xorFlip) reduced = makeNot(reduced, u1Type);
            }
        } else if (kind == grh::op::bitOr) {
            if ((posMask & negMask) != 0) {
                reduced = makeConstWord(1, 1, op);
            } else if (negMask == 0) {
                ValueId wIn = (posMask == allBits)
                    ? chunk.packedRead
                    : makeBinWord(grh::op::bitAnd, chunk.packedRead, makeConstWord(chunk.width, posMask, op));
                reduced = makeRed(grh::op::reduceOr, wIn);
            } else if (posMask == 0) {
                ValueId invQ = makeNot(chunk.packedRead, wordType);
                ValueId wIn = (negMask == allBits)
                    ? invQ
                    : makeBinWord(grh::op::bitAnd, invQ, makeConstWord(chunk.width, negMask, op));
                reduced = makeRed(grh::op::reduceOr, wIn);
            } else {
                // OR(Q[posMask], ~Q[negMask]) = reduceOr((Q ^ negMask) & (posMask | negMask))
                const uint64_t used = posMask | negMask;
                ValueId flipped = makeBinWord(grh::op::bitXor, chunk.packedRead, makeConstWord(chunk.width, negMask, op));
                ValueId wIn = (used == allBits)
                    ? flipped
                    : makeBinWord(grh::op::bitAnd, flipped, makeConstWord(chunk.width, used, op));
                reduced = makeRed(grh::op::reduceOr, wIn);
            }
        } else {
            // bitAnd: AND(Q[posMask], ~Q[negMask]) = reduceAnd((Q ^ negMask) | ~(posMask | negMask))
            if ((posMask & negMask) != 0) {
                reduced = makeConstWord(1, 0, op);
            } else if (negMask == 0) {
                ValueId wIn = (posMask == allBits)
                    ? chunk.packedRead
                    : makeBinWord(grh::op::bitOr, chunk.packedRead, makeConstWord(chunk.width, (~posMask) & allBits, op));
                reduced = makeRed(grh::op::reduceAnd, wIn);
            } else if (posMask == 0) {
                // AND(~Q[negMask]) == ~OR(Q[negMask]) -> 1 reduceOr + 1 bitNot (super cheap!)
                ValueId wIn = (negMask == allBits)
                    ? chunk.packedRead
                    : makeBinWord(grh::op::bitAnd, chunk.packedRead, makeConstWord(chunk.width, negMask, op));
                reduced = makeNot(makeRed(grh::op::reduceOr, wIn), u1Type);
            } else {
                const uint64_t used = posMask | negMask;
                ValueId flipped = makeBinWord(grh::op::bitXor, chunk.packedRead, makeConstWord(chunk.width, negMask, op));
                ValueId wIn = (used == allBits)
                    ? flipped
                    : makeBinWord(grh::op::bitOr, flipped, makeConstWord(chunk.width, (~used) & allBits, op));
                reduced = makeRed(grh::op::reduceAnd, wIn);
            }
        }

        graph.replaceAllUses(rootVal, reduced);
        if (graph.valueIsOutput(rootVal)) {
            graph.replaceOperands(op, std::span(&reduced, 1));
            graph.setOpKind(op, grh::op::assign);
        } else {
            dead.push_back(rootVal);
        }
        collapsed += internalOps;
    }

    return collapsed;
}

} // namespace

bool transposeBitPlanes(Graph& graph, std::size_t threads, bool keepDeclared)
{
    if (graph.metadata("grhsim.bitplane.order") || core::generationOption("bindings") != nullptr)
        return false;

    const auto t0 = std::chrono::steady_clock::now();
    constexpr std::size_t minLanes = 8;
    constexpr std::size_t maxWriters = 8;
    constexpr std::size_t maxReaderFanout = 32;
    constexpr unsigned maxDepth = 16;
    constexpr unsigned hashEnDepth = 2;
    constexpr unsigned hashDataDepth = 3;
    constexpr bool optCut = true;
    constexpr bool allowSinglePack = true;
    constexpr double packLeafWeight = 2.0;
    constexpr std::size_t maxPackRatioPct = 200;
    constexpr std::size_t maxMaskedWidth = 16;
    constexpr std::size_t maxUniformWidth = 64;
    constexpr std::size_t maxUnvecFanout = 8;
    const bool printStats = core::generationFlag("bitplane-stats", false);

    // 1. Collect all state declarations, readers, and writers in original declaration order.
    std::vector<StateEntry> states;
    struct RefRec {
        OperationId op{};
        OperationId target{};
        bool isRead = false;
        bool isLatch = false;
    };
    std::vector<RefRec> refs;
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind == grh::op::registerDecl || kind == grh::op::latch) {
            states.push_back({op, graph.operationDisplayName(op), {}, {}});
        } else if (sim::isWriter(kind)) {
            refs.push_back({op, {}, false, kind == sim::op::latchWritePort});
        } else if (grh::isRegisterReadPortKind(kind) || kind == grh::op::latchReadPort) {
            refs.push_back({op, {}, true, kind == grh::op::latchReadPort});
        }
    }
    if (states.size() < minLanes) return false;

    std::unordered_map<uint32_t, std::size_t> declToIdx;
    declToIdx.reserve(states.size() * 2);
    std::vector<std::string> originalOrder;
    originalOrder.reserve(states.size());
    for (std::size_t i = 0; i < states.size(); ++i) {
        declToIdx.emplace(states[i].decl.index, i);
        originalOrder.push_back(states[i].name);
    }

    parallelFor(refs.size(), threads, [&](std::size_t i) {
        refs[i].target = graph.referencedOperation(refs[i].op, refs[i].isLatch ? "latchSymbol" : "regSymbol");
    });
    for (const auto& r : refs) {
        const auto it = declToIdx.find(r.target.index);
        if (it == declToIdx.end()) continue;
        auto& st = states[it->second];
        (r.isRead ? st.readers : st.writers).push_back(r.op);
    }

    const auto opBoundaryMask = computeCombinationalBoundaryMasks(graph);
    const auto externalVals = externalPortValues(graph);

    auto isProtected = [&](const StateEntry& st) -> bool {
        if (graph.opAttrRange(st.decl).find("grhsim.initialXMask") ||
            readAttribute<bool>(graph, st.decl, "grhsim.initialXShadow").value_or(false) ||
            readAttribute<bool>(graph, st.decl, "grhsim.initialXPacked").value_or(false)) {
            return true;
        }
        const auto named = [&](OperationId op) {
            return keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(op));
        };
        if (named(st.decl) || std::ranges::any_of(st.writers, named)) return true;
        return std::ranges::any_of(st.readers, [&](OperationId r) {
            const auto res = graph.opResults(r).front();
            return named(r) || std::ranges::any_of(graph.valueUsers(res), [&](const ValueUser& u) {
                return graph.opKind(u.operation) == fixedPoint;
            });
        });
    };

    // 2. Filter candidate 1-bit two-state unsigned scalar registers and compute structural keys.
    StructHasher hasher(graph);
    std::vector<CandidateState> candidates;
    candidates.reserve(states.size() / 2);

    struct GroupKey {
        std::vector<std::tuple<uint32_t, uint64_t, uint64_t>> writerSigs;
        int32_t warmIsland = -1;
        uint64_t remoteReaderMask = 0;
        std::string scope;
        uint8_t fanoutBucket = 0;

        bool operator<(const GroupKey& o) const
        {
            return std::tie(writerSigs, warmIsland, remoteReaderMask, scope, fanoutBucket) <
                   std::tie(o.writerSigs, o.warmIsland, o.remoteReaderMask, o.scope, o.fanoutBucket);
        }
    };

    std::map<GroupKey, std::vector<std::size_t>> groups;
    std::size_t diagU1 = 0, diagSkipNoWrRd = 0, diagSkipProt = 0, diagSkipInit = 0;
    std::size_t diagSkipWrRdKind = 0, diagSkipFanout = 0, diagTooSmallGrp = 0;
    std::size_t diagDroppedMalformed = 0, diagDroppedProfit = 0;

    for (std::size_t si = 0; si < states.size(); ++si) {
        const auto& st = states[si];
        if (graph.opKind(st.decl) != grh::op::registerDecl) continue;
        const auto type = grh::stateLogicalType(graph, st.decl);
        if (type.kind != ValueType::Logic || type.domain != LogicDomain::TwoState ||
            !type.shape.empty() || type.width != 1 || type.isSigned) {
            continue;
        }
        ++diagU1;
        if (st.writers.empty() || st.writers.size() > maxWriters || st.readers.empty()) { ++diagSkipNoWrRd; continue; }
        if (isProtected(st)) { ++diagSkipProt; continue; }
        const auto init = grh::stateInitSpec(graph, st.decl);
        if (init.size() != 1 || init.front().kind != grh::InitKind::Constant ||
            init.front().random || init.front().seed ||
            init.front().start.value_or(0) != 0 || init.front().count.value_or(1) != 1) {
            ++diagSkipInit;
            continue;
        }
        const auto initBits = parseTwoStateLiteral(init.front().value, 1);

        // Validate all readers are plain scalar registerReadPort.
        std::size_t readerUses = 0;
        bool readersOk = true;
        OperationId sinkPackOp{};
        int64_t sinkPackBit = -1;
        for (const auto r : st.readers) {
            if (graph.opKind(r) != grh::op::registerReadPort || graph.opResults(r).size() != 1) {
                readersOk = false;
                break;
            }
            const ValueId rv = graph.opResults(r).front();
            if (!isU1(graph, rv)) {
                readersOk = false;
                break;
            }
            const auto users = graph.valueUsers(rv);
            readerUses += users.size();
            if (graph.valueIsOutput(rv) || externalVals.contains(rv)) readerUses += 1;
            if (!sinkPackOp) {
                for (const auto& u : users) {
                    const auto uk = graph.opKind(u.operation);
                    if (uk == grh::op::concat || uk == sim::op::bitpack) {
                        const auto nArgs = graph.opOperands(u.operation).size();
                        if (nArgs >= minLanes && nArgs <= 64) {
                            sinkPackOp = u.operation;
                            sinkPackBit = (uk == grh::op::concat)
                                ? static_cast<int64_t>(nArgs - 1 - u.operandIndex)
                                : static_cast<int64_t>(u.operandIndex);
                            break;
                        }
                    }
                }
            }
        }
        if (!readersOk) { ++diagSkipWrRdKind; continue; }

        // Validate all writers are registerWritePort(fire, en, data) with U1 en & data.
        std::vector<WriterRec> wrs;
        wrs.reserve(st.writers.size());
        bool writersOk = true;
        for (const auto wop : st.writers) {
            if (graph.opKind(wop) != sim::op::registerWritePort) {
                writersOk = false;
                break;
            }
            const auto args = graph.opOperands(wop);
            if (args.size() != 3 || !isU1(graph, args[1]) || !isU1(graph, args[2])) {
                writersOk = false;
                break;
            }
            const auto fireDef = graph.valueDef(args[0]);
            if (!fireDef) {
                writersOk = false;
                break;
            }
            const auto orderAttr = readAttribute<int64_t>(graph, wop, "writerOrder");
            if (!orderAttr) {
                writersOk = false;
                break;
            }
            wrs.push_back({wop, *orderAttr, args[0], args[1], args[2]});
        }
        if (!writersOk) { ++diagSkipWrRdKind; continue; }
        std::ranges::sort(wrs, {}, &WriterRec::order);

        // Wake-amplification guard: skip high-fanout global control flags unless they feed a shared pack/concat.
        if (readerUses > maxReaderFanout && !sinkPackOp) { ++diagSkipFanout; continue; }

        // Extract optional direct source-slice hint from primary writer data cone (depth 0..2).
        ValueId sliceSrc{};
        int64_t sliceLane = -1;
        {
            auto findSliceHint = [&](ValueId root) -> std::optional<SliceInfo> {
                std::array<std::pair<ValueId, unsigned>, 16> stack{};
                std::size_t top = 0;
                stack[top++] = {root, 0};
                std::optional<SliceInfo> best;
                while (top > 0) {
                    const auto [cur, d] = stack[--top];
                    const ValueId u = unwrapU1Assign(graph, cur);
                    if (const auto s = matchBitSlice(graph, u)) {
                        if (graph.valueWidth(s->src) >= static_cast<int32_t>(minLanes)) {
                            if (!best || s->src.index < best->src.index) best = s;
                        }
                        continue;
                    }
                    if (d >= 2) continue;
                    const auto def = graph.valueDef(u);
                    if (!def) continue;
                    const auto dk = graph.opKind(def);
                    if (dk == grh::op::bitNot || dk == grh::op::logicNot ||
                        dk == grh::op::bitAnd || dk == grh::op::bitOr || dk == grh::op::bitXor ||
                        dk == grh::op::eq || dk == grh::op::ne || dk == grh::op::mux) {
                        for (const auto a : graph.opOperands(def)) {
                            if (top < stack.size() && isU1(graph, a)) stack[top++] = {a, d + 1};
                        }
                    }
                }
                return best;
            };
            if (const auto s = findSliceHint(wrs.front().data)) {
                sliceSrc = s->src;
                sliceLane = s->bit;
            }
        }

        // Extract optional one-hot equality decoder hint `eq(X, const)` from writer enables/data (depth 0..2).
        ValueId eqSrc{};
        int64_t eqLane = -1;
        {
            auto findEqHint = [&](ValueId root) -> std::optional<EqConstInfo> {
                std::array<std::pair<ValueId, unsigned>, 16> stack{};
                std::size_t top = 0;
                stack[top++] = {root, 0};
                while (top > 0) {
                    const auto [cur, d] = stack[--top];
                    const ValueId u = unwrapU1Assign(graph, cur);
                    if (const auto e = matchEqConst(graph, u)) {
                        if (!e->isNe && graph.valueWidth(e->src) >= 3) return e;
                    }
                    if (d >= 2) continue;
                    const auto def = graph.valueDef(u);
                    if (!def) continue;
                    const auto dk = graph.opKind(def);
                    if (dk == grh::op::bitAnd || dk == grh::op::bitOr || dk == grh::op::bitNot ||
                        dk == grh::op::logicNot || dk == grh::op::mux) {
                        for (const auto a : graph.opOperands(def)) {
                            if (top < stack.size() && isU1(graph, a)) stack[top++] = {a, d + 1};
                        }
                    }
                }
                return std::nullopt;
            };
            for (const auto& w : wrs) {
                if (const auto e = findEqHint(w.enable)) {
                    eqSrc = e->src;
                    eqLane = static_cast<int64_t>(e->val);
                    break;
                }
            }
            if (!eqSrc) {
                if (const auto e = findEqHint(wrs.front().data)) {
                    eqSrc = e->src;
                    eqLane = static_cast<int64_t>(e->val);
                }
            }
        }

        GroupKey key;
        key.writerSigs.reserve(wrs.size());
        for (const auto& w : wrs) {
            key.writerSigs.emplace_back(w.fire.index, hasher.hash(w.enable, hashEnDepth),
                                        hasher.hash(w.data, hashDataDepth));
        }
        {
            uint64_t rMask = 0;
            for (const auto r : st.readers) {
                if (r.index < opBoundaryMask.size()) rMask |= opBoundaryMask[r.index];
            }
            // Keep output-cone (bit 62) & event-gate (bit 63) isolation.
            rMask &= ~((uint64_t{1} << 62) - 1ULL);
            key.remoteReaderMask = rMask;
        }
        key.scope = structuralScopeKey(st.name);
        // Coarse reader-fanout bucketing: keeps high-fanout control bits separate from low-fanout entry bits
        // without shattering contiguous 16/32/64-entry queues whose head has +1..2 extra uses.
        key.fanoutBucket = (readerUses <= 16) ? 0 : 1;

        const std::size_t candIdx = candidates.size();
        candidates.push_back({
            si,
            st.decl,
            static_cast<uint8_t>(initBits.as<uint64_t>().value_or(0) & 1ULL),
            key.warmIsland,
            readerUses,
            st.readers,
            std::move(wrs),
            sliceSrc,
            sliceLane,
            eqSrc,
            eqLane,
            sinkPackOp,
            sinkPackBit,
        });
        groups[std::move(key)].push_back(candIdx);
    }

    // 3. Build candidate 8..64-lane chunks with canonical source-slice / pack-bit / index ordering.
    std::vector<ChunkPlan> plannedChunks;
    for (auto& [key, memberIdxs] : groups) {
        if (memberIdxs.size() < minLanes) { diagTooSmallGrp += memberIdxs.size(); continue; }

        // Sub-group by common sliceSrc if most members slice from specific wide sources!
        std::map<uint32_t, std::vector<std::size_t>> bySliceSrc;
        std::vector<std::size_t> noSliceSrc;
        for (const auto ci : memberIdxs) {
            if (candidates[ci].sliceSrc && candidates[ci].sliceLane >= 0) {
                bySliceSrc[candidates[ci].sliceSrc.index].push_back(ci);
            } else {
                noSliceSrc.push_back(ci);
            }
        }

        struct OrderedBucket {
            std::vector<std::size_t> items;
            bool sliceAligned = false;
        };
        std::vector<OrderedBucket> buckets;
        for (auto& [srcIdx, vec] : bySliceSrc) {
            if (vec.size() >= minLanes) {
                // Sort by sliceLane ascending; split duplicate sliceLanes into separate buckets if needed.
                std::ranges::sort(vec, [&](std::size_t a, std::size_t b) {
                    return std::tie(candidates[a].sliceLane, candidates[a].decl.index) <
                           std::tie(candidates[b].sliceLane, candidates[b].decl.index);
                });
                // Check if all sliceLanes are distinct -> keep together in contiguous runs!
                std::vector<std::size_t> uniqueRun;
                std::vector<std::size_t> dupes;
                for (const auto ci : vec) {
                    if (!uniqueRun.empty() && candidates[ci].sliceLane == candidates[uniqueRun.back()].sliceLane) {
                        dupes.push_back(ci);
                    } else {
                        uniqueRun.push_back(ci);
                    }
                }
                if (uniqueRun.size() >= minLanes) buckets.push_back({std::move(uniqueRun), true});
                else noSliceSrc.insert(noSliceSrc.end(), uniqueRun.begin(), uniqueRun.end());
                noSliceSrc.insert(noSliceSrc.end(), dupes.begin(), dupes.end());
            } else {
                noSliceSrc.insert(noSliceSrc.end(), vec.begin(), vec.end());
            }
        }

        if (noSliceSrc.size() >= minLanes) {
            // Sub-group by common downstream concat/bitpack op when present.
            std::map<uint32_t, std::vector<std::size_t>> bySinkPack;
            std::vector<std::size_t> rest;
            for (const auto ci : noSliceSrc) {
                if (candidates[ci].sinkPackOp && candidates[ci].sinkPackBit >= 0) {
                    bySinkPack[candidates[ci].sinkPackOp.index].push_back(ci);
                } else {
                    rest.push_back(ci);
                }
            }
            for (auto& [opIdx, vec] : bySinkPack) {
                if (vec.size() >= minLanes) {
                    std::ranges::sort(vec, [&](std::size_t a, std::size_t b) {
                        return std::tie(candidates[a].sinkPackBit, candidates[a].decl.index) <
                               std::tie(candidates[b].sinkPackBit, candidates[b].decl.index);
                    });
                    buckets.push_back({std::move(vec), false});
                } else {
                    rest.insert(rest.end(), vec.begin(), vec.end());
                }
            }
            if (rest.size() >= minLanes) {
                // Sub-group by common one-hot decoder eqSrc (e.g. `io_waddr == k`) when present!
                std::map<uint32_t, std::vector<std::size_t>> byEqSrc;
                std::vector<std::size_t> finalRest;
                for (const auto ci : rest) {
                    if (candidates[ci].eqSrc && candidates[ci].eqLane >= 0) {
                        byEqSrc[candidates[ci].eqSrc.index].push_back(ci);
                    } else {
                        finalRest.push_back(ci);
                    }
                }
                for (auto& [srcIdx, vec] : byEqSrc) {
                    if (vec.size() >= minLanes) {
                        std::ranges::sort(vec, [&](std::size_t a, std::size_t b) {
                            return std::tie(candidates[a].eqLane, candidates[a].decl.index) <
                                   std::tie(candidates[b].eqLane, candidates[b].decl.index);
                        });
                        std::vector<std::size_t> uniqueRun;
                        std::vector<std::size_t> dupes;
                        for (const auto ci : vec) {
                            if (!uniqueRun.empty() && candidates[ci].eqLane == candidates[uniqueRun.back()].eqLane) {
                                dupes.push_back(ci);
                            } else {
                                uniqueRun.push_back(ci);
                            }
                        }
                        if (uniqueRun.size() >= minLanes) buckets.push_back({std::move(uniqueRun), false});
                        else finalRest.insert(finalRest.end(), uniqueRun.begin(), uniqueRun.end());
                        finalRest.insert(finalRest.end(), dupes.begin(), dupes.end());
                    } else {
                        finalRest.insert(finalRest.end(), vec.begin(), vec.end());
                    }
                }
                if (finalRest.size() >= minLanes) {
                    // Sort deterministically by (has numeric hint, numeric index hint, symbol name, decl index)
                    // with a strict weak ordering so entries_0..63 pack in natural index order.
                    std::ranges::sort(finalRest, [&](std::size_t a, std::size_t b) {
                        const auto ia = extractTrailingIndexHint(states[candidates[a].stateIdx].name);
                        const auto ib = extractTrailingIndexHint(states[candidates[b].stateIdx].name);
                        return std::tuple{ia < 0, ia, std::string_view(states[candidates[a].stateIdx].name),
                                          candidates[a].decl.index} <
                               std::tuple{ib < 0, ib, std::string_view(states[candidates[b].stateIdx].name),
                                          candidates[b].decl.index};
                    });
                    buckets.push_back({std::move(finalRest), false});
                }
            }
        }

        for (const auto& ob : buckets) {
            const auto& bucket = ob.items;
            // Break into contiguous sliceSrc runs ONLY for explicitly slice-aligned buckets!
            std::size_t runStart = 0;
            while (runStart < bucket.size()) {
                std::size_t runEnd = bucket.size();
                if (ob.sliceAligned && candidates[bucket[runStart]].sliceSrc) {
                    for (std::size_t j = runStart + 1; j < bucket.size(); ++j) {
                        if (candidates[bucket[j]].sliceSrc != candidates[bucket[runStart]].sliceSrc ||
                            candidates[bucket[j]].sliceLane !=
                                candidates[bucket[runStart]].sliceLane + static_cast<int64_t>(j - runStart)) {
                            runEnd = j;
                            break;
                        }
                    }
                }
                const std::size_t runLen = runEnd - runStart;
                if (runLen >= minLanes) {
                    // Check whether this run has any per-lane (non-uniform) writer enable.
                    // Capping per-lane masked chunk width bounds wake amplification 1-(1-p)^W
                    // and preserves intra-island parallelism on wide many-core islands!
                    bool hasPerLaneEnable = false;
                    const auto& refWrs = candidates[bucket[runStart]].writers;
                    for (std::size_t p = 0; p < refWrs.size() && !hasPerLaneEnable; ++p) {
                        const ValueId en0 = unwrapU1Assign(graph, refWrs[p].enable);
                        for (std::size_t j = runStart + 1; j < runEnd; ++j) {
                            if (unwrapU1Assign(graph, candidates[bucket[j]].writers[p].enable) != en0) {
                                hasPerLaneEnable = true;
                                break;
                            }
                        }
                    }
                    const bool local = false;
                    const std::size_t maxW = hasPerLaneEnable
                        ? std::max(minLanes, maxMaskedWidth)
                        : std::max(minLanes, maxUniformWidth);
                    // Balanced chunking into <= maxW-lane chunks so tails (e.g. 68 = 34+34) are not dropped!
                    std::size_t pos = runStart;
                    while (pos < runEnd) {
                        const std::size_t rem = runEnd - pos;
                        std::size_t len = std::min<std::size_t>(maxW, rem);
                        if (rem > maxW && rem < maxW + minLanes) {
                            len = rem / 2;
                        }
                        if (len >= minLanes) {
                            ChunkPlan cp;
                            cp.chunkId = plannedChunks.size();
                            cp.local = local;
                            cp.width = static_cast<int32_t>(len);
                            cp.lanes.reserve(len);
                            uint64_t initW = 0;
                            for (std::size_t k = 0; k < len; ++k) {
                                const auto* cand = &candidates[bucket[pos + k]];
                                cp.lanes.push_back(cand);
                                if (cand->initBit) initW |= (uint64_t{1} << k);
                            }
                            cp.initWord = initW;
                            plannedChunks.push_back(std::move(cp));
                        }
                        pos += len;
                    }
                }
                runStart = runEnd;
            }
        }
    }

    if (plannedChunks.empty()) return false;

    // 4. Dropping or splitting a chunk invalidates other packed-read hits.
    // Rebuild until stable. Each change strictly drops lanes or halves a wide trial.
    std::vector<uint8_t> keepChunk(plannedChunks.size(), 1);
    std::unordered_map<uint32_t, PackedLaneLoc> readValToLoc;

    auto rebuildReadMap = [&]() {
        readValToLoc.clear();
        for (std::size_t cid = 0; cid < plannedChunks.size(); ++cid) {
            if (!keepChunk[cid]) continue;
            const auto& cp = plannedChunks[cid];
            for (std::size_t k = 0; k < cp.lanes.size(); ++k) {
                for (const auto r : cp.lanes[k]->readers) {
                    readValToLoc.emplace(graph.opResults(r).front().index,
                                         PackedLaneLoc{cid, static_cast<int32_t>(k)});
                }
            }
        }
    };

    for (;;) {
        rebuildReadMap();
        std::unordered_set<uint32_t> packedConsumers;
        std::vector<ValueId> unused;
        collapseForwardReadUsers(graph, readValToLoc, plannedChunks, unused, &packedConsumers);
        for (const auto& cp : plannedChunks)
            if (keepChunk[cp.chunkId])
                for (const auto* lane : cp.lanes)
                    for (const auto& wr : lane->writers) packedConsumers.insert(wr.op.index);
        const auto dryOwned = computeExclusivelyOwned(graph, plannedChunks, &keepChunk, externalVals, keepDeclared);
        ConeVectorizer dryVec(graph, hasher, readValToLoc, plannedChunks, dryOwned, maxDepth, optCut, packLeafWeight);
        std::vector<ChunkPlan> retries;
        bool droppedAny = false;
        for (std::size_t cid = 0; cid < plannedChunks.size(); ++cid) {
            if (!keepChunk[cid]) continue;
            const auto& cp = plannedChunks[cid];
            const auto cost = dryVec.dryRunChunk(cp);
            const std::size_t w = cp.lanes.size();
            const std::size_t numWriters = cp.lanes.front()->writers.size();
            // Reject malformed single-level binary slice mismatch (preserves strict binary slice bank contract).
            if (cost.malformedDepth1BinarySlice) {
                keepChunk[cid] = 0;
                diagDroppedMalformed += w;
                droppedAny = true;
                continue;
            }
            // Count extracts per read, not per use. Exclusive scalar cones
            // consumed by packed writers and matched forward trees can disappear.
            std::size_t extracts = 0, retained = 0, maxUses = 0;
            for (const auto* lane : cp.lanes) {
                maxUses = std::max(maxUses, lane->readerUses);
                for (const auto r : lane->readers) {
                    const auto v = graph.opResults(r).front();
                    const bool escapes = externalVals.contains(v) || graph.valueIsOutput(v) ||
                        graph.valueIsInout(v) || std::ranges::any_of(graph.valueUsers(v), [&](auto u) {
                            if (packedConsumers.contains(u.operation.index)) return false;
                            const auto res = graph.opResults(u.operation);
                            return res.size() != 1 || !dryOwned.contains(res.front().index);
                        });
                    if (escapes) ++extracts;
                    else ++retained;
                }
            }
            // One unit per extract or gather leaf. Mask construction and
            // reduceOr are in createdWordOps, charge the ordered RMW separately.
            const auto writerSavings = 2 * (w - 1) * numWriters;
            const auto savedScore = cost.collapsedOps + writerSavings + (w - 1) + retained;
            const auto addedScore = cost.boundaryPackLeaves + 2 * cost.createdWordOps +
                                    extracts + 3 * cost.maskedWriters + (cost.sharedInputs + 3) / 4;
            const bool wide = cost.maskedWriters && w > std::max(minLanes, maxMaskedWidth);
            const auto fanIn = cost.boundaryPackLeaves * 100ULL;
            const bool relaxed = wide || fanIn > maxPackRatioPct * w;
            // Bound escapes relative to eliminated writer work. A single
            // writer must keep at least half its reads packed. Multi-writer
            // banks may pay for more extracts, but never high scalar fanout.
            const bool strongLocal = cp.local && maxUses <= 2 && 4 * extracts <= writerSavings &&
                savedScore >= addedScore + 2 * w && fanIn <= (maxPackRatioPct + 100) * w;
            const bool singlePackWin = allowSinglePack && cost.boundaryPackLeaves <= w &&
                savedScore > addedScore && maxUses <= maxUnvecFanout;
            const bool vectorized = cost.collapsedOps >= w || cost.alignedSliceHits ||
                cost.packedReadHits || cost.oneHotHits || singlePackWin || strongLocal;
            if (wide && !strongLocal && w >= minLanes * 2) {
                // A failed wide trial must not evict profitable narrow siblings.
                for (std::size_t start : {std::size_t{0}, w / 2}) {
                    auto& half = retries.emplace_back();
                    const auto end = start ? w : w / 2;
                    half.local = true;
                    half.lanes.assign(cp.lanes.begin() + start, cp.lanes.begin() + end);
                    half.width = static_cast<int32_t>(end - start);
                    half.initWord = (cp.initWord >> start) & ((uint64_t{1} << half.width) - 1);
                }
                keepChunk[cid] = 0;
                droppedAny = true;
            } else if ((relaxed && !strongLocal) || !vectorized || savedScore <= addedScore) {
                keepChunk[cid] = 0;
                diagDroppedProfit += w;
                droppedAny = true;
            } else {
                plannedChunks[cid].recovered = relaxed;
                plannedChunks[cid].dryCollapsed = cost.collapsedOps;
                plannedChunks[cid].dryWordOps = cost.createdWordOps;
                plannedChunks[cid].dryPackLeaves = cost.boundaryPackLeaves;
                plannedChunks[cid].dryAlignedSlices = cost.alignedSliceHits;
                plannedChunks[cid].dryPackedReads = cost.packedReadHits;
                plannedChunks[cid].dryOneHot = cost.oneHotHits;
            }
        }
        if (!droppedAny) break;
        for (auto& half : retries) {
            half.chunkId = plannedChunks.size();
            plannedChunks.push_back(std::move(half));
            keepChunk.push_back(1);
        }
    }

    // Compact surviving chunks.
    std::vector<ChunkPlan> finalChunks;
    finalChunks.reserve(plannedChunks.size());
    for (std::size_t cid = 0; cid < plannedChunks.size(); ++cid) {
        if (!keepChunk[cid]) continue;
        plannedChunks[cid].chunkId = finalChunks.size();
        finalChunks.push_back(std::move(plannedChunks[cid]));
    }
    if (finalChunks.empty()) return false;

    // 5. Phase A: Update lane-0 registerDecl IN-PLACE (preserving exact base symbol for warm-start
    //    island assignment compatibility!) and allocate ONE packed registerReadPort per chunk.
    readValToLoc.clear();
    int64_t totalFieldsPacked = 0;
    for (auto& cp : finalChunks) {
        const auto& base = *cp.lanes.front();
        cp.packedDecl = base.decl;
        cp.packedName = states[base.stateIdx].name;
        const LogicalType packedType{ValueType::Logic, cp.width, false, LogicDomain::TwoState, {}};

        // Allocate packed read port before mutating old readers.
        const auto originRead = base.readers.front();
        const auto originReadVal = graph.opResults(originRead).front();
        const auto readRes = graph.createTemporaryValue(packedType);
        const auto readOp = graph.createTemporaryOperation(grh::op::registerReadPort);
        graph.addResult(readOp, readRes);
        graph.setAttr(readOp, "regSymbol", cp.packedName);
        copyMeta(graph, readOp, originRead);
        graph.copyValueSrcLoc(readRes, graph, originReadVal);
        cp.packedRead = readRes;

        for (std::size_t k = 0; k < cp.lanes.size(); ++k) {
            for (const auto r : cp.lanes[k]->readers) {
                readValToLoc.emplace(graph.opResults(r).front().index,
                                     PackedLaneLoc{cp.chunkId, static_cast<int32_t>(k)});
            }
        }
        totalFieldsPacked += cp.width;
    }

    // 6. Phase B: Vectorize all ordered write ports (uniform enable -> registerWritePort,
    //    per-lane enable -> registerWriteMaskPort(fire, reduceOr(EN), D, EN)) across all chunks!
    const auto finalOwned = computeExclusivelyOwned(graph, finalChunks, nullptr, externalVals, keepDeclared);
    ConeVectorizer vectorizer(graph, hasher, readValToLoc, finalChunks, finalOwned, maxDepth, optCut, packLeafWeight);
    std::vector<ValueId> dead;
    std::size_t origWritersTotal = 0;
    std::size_t newUnmaskedWriters = 0;
    std::size_t newMaskedWriters = 0;
    ValueId sharedConstOne{};
    auto getConstOne = [&](OperationId origin) -> ValueId {
        if (!sharedConstOne) {
            const LogicalType u1{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
            sharedConstOne = graph.createTemporaryValue(u1);
            const auto cop = graph.createTemporaryOperation(grh::op::constant);
            graph.addResult(cop, sharedConstOne);
            graph.setAttr(cop, "constValue", std::string("1'h1"));
            copyMeta(graph, cop, origin);
        }
        return sharedConstOne;
    };

    for (auto& cp : finalChunks) {
        const std::size_t w = cp.lanes.size();
        const auto& base = *cp.lanes.front();
        const std::size_t numWriters = base.writers.size();
        const uint64_t allMask = (cp.width == 64) ? ~uint64_t{0} : ((uint64_t{1} << cp.width) - 1ULL);

        for (std::size_t p = 0; p < numWriters; ++p) {
            origWritersTotal += w;
            const auto& baseW = base.writers[p];
            std::vector<ValueId> ens(w), datas(w);
            bool uniformEn = true;
            const ValueId en0 = unwrapU1Assign(graph, baseW.enable);
            for (std::size_t k = 0; k < w; ++k) {
                ens[k] = unwrapU1Assign(graph, cp.lanes[k]->writers[p].enable);
                datas[k] = unwrapU1Assign(graph, cp.lanes[k]->writers[p].data);
                if (ens[k] != en0) uniformEn = false;
            }

            if (uniformEn) {
                // Check constant-zero enable -> omit dead writer.
                if (const auto c = constantU1(graph, en0); c && *c == 0) continue;
                const ValueId dataWord = vectorizer.emitTuple(datas, baseW.op);
                const auto writer = graph.createTemporaryOperation(sim::op::registerWritePort);
                graph.addOperand(writer, baseW.fire);
                graph.addOperand(writer, baseW.enable);
                graph.addOperand(writer, dataWord);
                graph.setAttr(writer, "regSymbol", cp.packedName);
                graph.setAttr(writer, "writerOrder", baseW.order);
                copyMeta(graph, writer, baseW.op);
                ++newUnmaskedWriters;
                ++cp.emittedUnmasked;
            } else {
                const ValueId enWord = vectorizer.emitTuple(ens, baseW.op);
                // Check if enWord folded to a constant (0 or all-1s).
                if (const auto edef = graph.valueDef(enWord); edef && graph.opKind(edef) == grh::op::constant) {
                    if (const auto lit = graph.opAttrRange(edef).find("constValue")) {
                        const uint64_t ev = parseTwoStateLiteral(lit->value().asString(), cp.width)
                                                .as<uint64_t>().value_or(0);
                        if (ev == 0) continue;
                        if ((ev & allMask) == allMask) {
                            const ValueId dataWord = vectorizer.emitTuple(datas, baseW.op);
                            const auto writer = graph.createTemporaryOperation(sim::op::registerWritePort);
                            graph.addOperand(writer, baseW.fire);
                            graph.addOperand(writer, getConstOne(baseW.op));
                            graph.addOperand(writer, dataWord);
                            graph.setAttr(writer, "regSymbol", cp.packedName);
                            graph.setAttr(writer, "writerOrder", baseW.order);
                            copyMeta(graph, writer, baseW.op);
                            ++newUnmaskedWriters;
                            ++cp.emittedUnmasked;
                            continue;
                        }
                    }
                }
                const ValueId dataWord = vectorizer.emitTuple(datas, baseW.op);
                const LogicalType u1{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
                const ValueId anyEn = graph.createTemporaryValue(u1);
                const auto redOp = graph.createTemporaryOperation(grh::op::reduceOr);
                graph.addOperand(redOp, enWord);
                graph.addResult(redOp, anyEn);
                copyMeta(graph, redOp, baseW.op);

                const auto writer = graph.createTemporaryOperation(sim::op::registerWriteMaskPort);
                graph.addOperand(writer, baseW.fire);
                graph.addOperand(writer, anyEn);
                graph.addOperand(writer, dataWord);
                graph.addOperand(writer, enWord);
                graph.setAttr(writer, "regSymbol", cp.packedName);
                graph.setAttr(writer, "writerOrder", baseW.order);
                copyMeta(graph, writer, baseW.op);
                ++newMaskedWriters;
                ++cp.emittedMasked;
            }
        }
    }

    // 7. Phase C1: Forward read-user collapsing (concat/bitpack & associative reduction trees).
    const std::size_t fwdCollapsed = collapseForwardReadUsers(graph, readValToLoc, finalChunks, dead);

    // 8. Phase C2: Rewrite lane-0 registerDecl in-place, rewrite old registerReadPorts to sliceStatic,
    //    and erase old writers + lane 1..W-1 registerDecls.
    std::size_t diagSliceReadsTotal = 0;
    std::vector<OperationId> rewrittenReads;
    if (printStats) rewrittenReads.reserve(static_cast<std::size_t>(totalFieldsPacked));
    for (auto& cp : finalChunks) {
        const LogicalType packedType{ValueType::Logic, cp.width, false, LogicDomain::TwoState, {}};
        std::vector<std::string> viewNames;
        viewNames.reserve(cp.lanes.size());

        for (std::size_t k = 0; k < cp.lanes.size(); ++k) {
            const auto& cand = *cp.lanes[k];
            viewNames.push_back(states[cand.stateIdx].name);

            for (const auto r : cand.readers) {
                ++diagSliceReadsTotal;
                if (printStats) rewrittenReads.push_back(r);
                graph.eraseAttr(r, "regSymbol");
                graph.setOpKind(r, grh::op::sliceStatic);
                graph.replaceOperands(r, std::span(&cp.packedRead, 1));
                graph.setAttr(r, "sliceStart", static_cast<int64_t>(k));
                graph.setAttr(r, "sliceEnd", static_cast<int64_t>(k));
                const ValueId rv = graph.opResults(r).front();
                if (graph.valueUsers(rv).empty() && !graph.valueIsOutput(rv)) {
                    dead.push_back(rv);
                }
            }
            for (const auto& wr : cand.writers) {
                const auto args = graph.opOperands(wr.op);
                dead.push_back(args[1]);
                dead.push_back(args[2]);
                if (!keepDeclared) {
                    if (const auto sym = graph.operationSymbol(wr.op); sym.valid())
                        graph.removeDeclaredSymbol(sym);
                }
                if (!graph.eraseOpUnchecked(wr.op))
                    throw std::runtime_error("Cannot erase bit-plane original registerWritePort");
            }
            if (k > 0) {
                if (!keepDeclared) {
                    if (const auto sym = graph.operationSymbol(cand.decl); sym.valid())
                        graph.removeDeclaredSymbol(sym);
                }
                if (!graph.eraseOpUnchecked(cand.decl))
                    throw std::runtime_error("Cannot erase bit-plane merged registerDecl");
            }
        }

        // Update lane-0 registerDecl in-place with packed type, packed initializer, and view names.
        grh::setStateLogicalType(graph, cp.packedDecl, packedType);
        grh::setStateInitSpec(graph, cp.packedDecl,
                              {{grh::InitKind::Constant, makeDecLiteral(cp.width, cp.initWord)}});
        graph.setAttr(cp.packedDecl, "grhsim.bitplane.names", std::move(viewNames));
    }

    graph.setMetadata("grhsim.bitplane.order", std::move(originalOrder));
    graph.setMetadata("grhsim.bitplane.count", static_cast<int64_t>(finalChunks.size()));
    graph.setMetadata("grhsim.bitplane.fields", totalFieldsPacked);

    reclaimStateOperands(graph, std::move(dead), keepDeclared);
    refreshReadAccesses(graph);

    if (printStats) {
        std::unordered_set<uint32_t> aliveOps;
        aliveOps.reserve(graph.operations().size());
        for (const auto op : graph.operations()) aliveOps.insert(op.index);
        std::size_t diagSliceReadsDead = 0;
        for (const auto r : rewrittenReads) {
            if (!aliveOps.contains(r.index)) ++diagSliceReadsDead;
        }
        std::size_t recovered = 0;
        for (const auto& cp : finalChunks)
            if (cp.recovered) recovered += cp.lanes.size();
        std::fprintf(stderr, "[grhsim-bitplane-local] recoveredFields=%zu survivingSlices=%zu\n",
                     recovered, diagSliceReadsTotal - diagSliceReadsDead);
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr,
            "[grhsim-bitplane] planes=%zu fields=%lld origWriters=%zu newWriters=%zu(unmasked=%zu,masked=%zu) "
            "bwdLogic=%zu(1u=%zu,mu=%zu) oneHot=%zu fwdCollapsed=%zu wordOps=%zu packOps=%zu(leaves=%zu) "
            "sliceReads=%zu(dead=%zu) warmStart=%d time=%.1fms\n"
            "[grhsim-bitplane-filter] u1=%zu skipNoWrRd=%zu skipProt=%zu skipInit=%zu skipWrRdKind=%zu "
            "skipFanout=%zu cands=%zu tooSmallGrp=%zu dropMalf=%zu dropProfit=%zu packed=%lld\n",
            finalChunks.size(),
            static_cast<long long>(totalFieldsPacked),
            origWritersTotal,
            newUnmaskedWriters + newMaskedWriters,
            newUnmaskedWriters,
            newMaskedWriters,
            vectorizer.collapsedLogicOps(),
            vectorizer.collapsedSingleUserOps(),
            vectorizer.collapsedMultiUserOps(),
            vectorizer.oneHotDecoders(),
            fwdCollapsed,
            vectorizer.createdWordOps(),
            vectorizer.createdPackOps(),
            vectorizer.createdPackLeaves(),
            diagSliceReadsTotal,
            diagSliceReadsDead,
            0,
            ms,
            diagU1, diagSkipNoWrRd, diagSkipProt, diagSkipInit, diagSkipWrRdKind,
            diagSkipFanout, candidates.size(), diagTooSmallGrp, diagDroppedMalformed,
            diagDroppedProfit, static_cast<long long>(totalFieldsPacked));
        if (!vectorizer.boundaryLeafKinds().empty()) {
            std::vector<std::pair<std::size_t, OperationKind>> topKinds;
            for (const auto& [k, cnt] : vectorizer.boundaryLeafKinds()) topKinds.emplace_back(cnt, k);
            std::ranges::sort(topKinds, std::greater<>{});
            std::fprintf(stderr, "[grhsim-bitplane-boundary]");
            for (std::size_t i = 0; i < std::min<std::size_t>(10, topKinds.size()); ++i) {
                const auto* def = findOpDefinition(topKinds[i].second);
                const std::string nm = def ? std::string(def->name) : std::to_string(static_cast<int>(topKinds[i].second));
                std::fprintf(stderr, " %s=%zu", nm.c_str(), topKinds[i].first);
            }
            std::fprintf(stderr, "\n");
        }
    }
    return true;
}

} // namespace wolvrix::lib::transform::simplify
