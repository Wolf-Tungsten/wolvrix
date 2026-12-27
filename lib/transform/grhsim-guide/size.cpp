#include "transform/grhsim-guide/size.hpp"

#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-emit/shape.hpp"

#include <algorithm>

namespace wolvrix::lib::transform::guide {

namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

std::size_t emissionSizeWidth(const core::Graph& graph, core::OperationId operation)
{
    const auto kind = graph.opKind(operation);
    auto operands = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    int32_t width = 0;
    if (sim::isWriter(kind)) {
        const auto data = sim::writerDataOperandIndex(kind, operands.size());
        const auto firstData = kind == sim::op::latchWritePort ? 1u : 2u;
        const bool indexed = kind == sim::op::registerWriteArrayPort || kind == sim::op::registerWriteArrayMaskPort;
        if (!data || *data != firstData + indexed || kind == sim::op::registerFillPort)
            return 0;
        const auto state = grh::stateLogicalType(graph, sim::writerTarget(graph, operation));
        if (state.kind != core::ValueType::Logic || state.shape.size() != indexed || state.leafWidth() > 64)
            return 0;
        width = state.leafWidth();
    } else {
        if (results.size() != 1 || (kind == grh::op::concat && operands.size() != 2))
            return 0;
        if (kind == grh::op::sliceArray || kind == grh::op::registerReadArrayPort) {
            core::LogicalType array;
            if (kind == grh::op::sliceArray && operands.size() == 2) {
                array = graph.valueLogicalType(operands.front());
                operands = operands.subspan(1);
            } else if (kind == grh::op::registerReadArrayPort && operands.size() == 1) {
                const auto state = partition::stateDeclaration(graph, operation);
                if (state) array = grh::stateLogicalType(graph, state);
            }
            if (array.kind != core::ValueType::Logic || array.shape.size() != 1 ||
                graph.valueWidth(results.front()) != array.leafWidth())
                return 0;
        }
    }

    for (const auto values : {operands, results}) {
        for (const auto value : values) {
            if (graph.valueType(value) != core::ValueType::Logic || !graph.valueShape(value).empty())
                return 0;
            width = std::max(width, graph.valueWidth(value));
        }
    }
    return static_cast<std::size_t>(width);
}

std::optional<std::size_t> estimateEmissionSize(core::OperationKind kind, std::size_t width) noexcept
{
    // Count the operators in the canonical lowering's body (including its
    // plain result store), before storage, masks/casts used for normalization,
    // scope guards and cross-node publication are chosen. Count loop syntax
    // once and use the larger canonical branch when the key lacks a detail.
    if (width == 0 || width > static_cast<std::size_t>(emit::nativeWidthLimit))
        return std::nullopt;

    constexpr std::size_t store = 1;
    using namespace dialect::grh::op;
    switch (kind) {
    // E-10: Lowering::pure, Lowering::publish, literal.
    case constant: {
        if (width <= 64) return store;
        const auto words = (width + 63) / 64;
        return store + words + (words - 1); // Every limb shifted, then ORed together.
    }
    case assign:
        return store;
    case add:
    case sub:
    case mul:
    case eq:
    case ne:
    case caseEq:
    case caseNe:
    case wildcardEq:
    case wildcardNe:
    case lt:
    case le:
    case gt:
    case ge:
    case bitAnd:
    case bitOr:
    case bitXor:
    case bitNot:
    case logicNot:
    case reduceAnd:
    case reduceNand:
    case reduceOr:
        return store + 1;
    case bitXnor:
    case reduceNor:
        return store + 1 + 1;
    case div:
    case mod:
        return store + 1 + 1 + 1; // Quotient/remainder, zero test, select.
    case logicAnd:
    case logicOr:
        return store + 2 + 1; // Two nonzero tests and short circuit.
    case reduceXor:
    case reduceXnor:
        // Temporary + for(init / comparison / multiply) + XOR/shift + low bit.
        return store + 1 + 3 + 2 + 1 + (kind == reduceXnor);

    // E-11: Lowering::pure and Lowering::assembly.
    case sliceStatic:
        return store + 1; // The overlapping scalar slice shifts once.
    case shl:
    case lShr:
    case sliceDynamic:
        return store + 1 + 1 + 1; // Shift, range test, and select.
    case aShr:
        return store + 1 + 1 + 1 + 2; // Also select the signed overflow fill.
    case sim::op::ctz: case sim::op::clz: return store + 3;
    case sim::op::popcount: return store + 1;
    case sim::op::bitpack: return store + 2 * width - 2;
    case sim::op::oneHotMux: return store + 4 * width;
    case concat:
        // Accumulator init, then two shift/ORs (flat) or one shift/OR,
        // one pair declaration and one assignment (pair tree).
        return store + 1 + 4;
    case replicate:
        return store + 1 + 3 + 3; // Temporary, for control, multiply/shift/OR.

    // E-12 and E-13: Lowering::pure, before local rewrites and caching.
    case mux:
        return store + 1 + 1; // Nonzero test and select.
    case registerReadPort:
    case latchReadPort:
        return store; // Read the scalar member directly.
    case sliceArray:
    case registerReadArrayPort:
        return store + 1 + 2; // Subscript, optional range test and select.

    // E-14: Lowering::make, with the posedge/negedge pulse expression.
    case sim::op::edgeDetect:
        return store + 2 + 2 + 1; // Sample/test, detect, and update history.

    // E-18: Lowering::write. Count the unshared Compute write's enable
    // test, next-value binding, change comparison and store. The indexed
    // variant adds range test/conjunction, offset multiply/add, subscript
    // and cell binding. A mask adds nonzero test/conjunction and four bit ops.
    case sim::op::registerWritePort:
        return store + 3;
    case sim::op::registerWriteMaskPort:
    case sim::op::latchWritePort:
        return store + 3 + 6;
    case sim::op::registerWriteArrayPort:
        return store + 3 + 6;
    case sim::op::registerWriteArrayMaskPort:
        return store + 3 + 6 + 6;
    default:
        return std::nullopt;
    }
}

OpCostFeatures estimateZen4OpCost(const core::Graph& graph, core::OperationId operation)
{
    return estimateZen4OpCost(graph, operation, cost::HwCostPriors{});
}

OpCostFeatures estimateZen4OpCost(const core::Graph& graph, core::OperationId operation,
                                  const cost::HwCostPriors& priors)
{
    OpCostFeatures f;
    const auto kind = graph.opKind(operation);
    const auto operands = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    f.inputCount = static_cast<std::uint16_t>(std::min<std::size_t>(operands.size(), 65535));

    std::uint32_t maxWidth = 0;
    std::uint32_t resWidth = 0;
    std::uint32_t arrayElems = 1;
    for (const auto v : results) {
        const auto lt = graph.valueLogicalType(v);
        const auto w = static_cast<std::uint32_t>(std::max<std::int32_t>(0, lt.width));
        resWidth = std::max(resWidth, w);
        maxWidth = std::max(maxWidth, w);
        if (!lt.shape.empty()) {
            std::uint32_t elems = 1;
            for (const auto d : lt.shape)
                elems *= static_cast<std::uint32_t>(std::max<std::int64_t>(1, d));
            arrayElems = std::max(arrayElems, elems);
        }
    }
    for (const auto v : operands) {
        const auto lt = graph.valueLogicalType(v);
        const auto w = static_cast<std::uint32_t>(std::max<std::int32_t>(0, lt.width));
        maxWidth = std::max(maxWidth, w);
    }
    f.width = maxWidth;
    const std::uint32_t limbs = std::max<std::uint32_t>(1, (maxWidth + 63u) / 64u);
    f.limbCount = static_cast<std::uint16_t>(std::min<std::uint32_t>(limbs, 65535));
    f.wideArithmetic = (maxWidth > 64);
    f.fidelity = cost::CostFidelity::Derived;

    // Pure local Zen-4 body ticks (2.40 GHz invariant TSC, chi_T = f_TSC / f_core = 0.80).
    // Strictly topology-invariant: localBody8 == localBody64.
    const double chi = std::clamp(priors.coreToTscRatio, 0.25, 2.0);
    const double n = static_cast<double>(limbs);
    double coreCycles = 1.0;

    using namespace dialect::grh::op;
    switch (kind) {
    case constant:
        f.uops = (maxWidth <= 64) ? 0.5 : (0.75 * n);
        f.depLatencyCycles = (maxWidth <= 64) ? 0.3 : (0.6 * n);
        coreCycles = (maxWidth <= 64) ? 0.30 : (0.625 * n);
        break;
    case assign:
        if (arrayElems > 1) {
            const double elems = static_cast<double>(std::min<std::uint32_t>(arrayElems, 256));
            f.uops = 1.0 + elems;
            f.loadUops = static_cast<std::uint16_t>(std::min<std::uint32_t>(arrayElems, 256));
            f.storeUops = f.loadUops;
            f.depLatencyCycles = 1.0 + 0.5 * elems;
            coreCycles = 1.25 + 0.50 * elems;
        } else {
            f.uops = (maxWidth <= 64) ? 1.0 : (1.5 * n);
            f.depLatencyCycles = (maxWidth <= 64) ? 0.5 : (1.0 * n);
            coreCycles = (maxWidth <= 64) ? 0.44 : (0.94 * n);
        }
        break;
    case bitAnd:
    case bitOr:
    case bitXor:
    case bitNot:
    case bitXnor:
    case logicNot:
    case logicAnd:
    case logicOr:
        f.uops = (maxWidth <= 64) ? 1.0 : (1.5 * n);
        f.depLatencyCycles = (maxWidth <= 64) ? 1.0 : (1.0 + 0.5 * n);
        coreCycles = (maxWidth <= 64) ? 0.81 : (1.375 * n);
        break;
    case eq:
    case ne:
    case caseEq:
    case caseNe:
    case wildcardEq:
    case wildcardNe:
        f.uops = (maxWidth <= 64) ? 1.5 : (2.0 * n);
        f.depLatencyCycles = (maxWidth <= 64) ? 1.0 : (1.5 + 0.5 * n);
        coreCycles = (maxWidth <= 64) ? 1.06 : (1.75 * n);
        break;
    case reduceAnd:
    case reduceNand:
    case reduceOr:
    case reduceNor:
        f.uops = (maxWidth <= 64) ? 1.5 : (2.0 * n);
        f.depLatencyCycles = (maxWidth <= 64) ? 1.0 : (1.5 + 0.5 * n);
        coreCycles = (maxWidth <= 64) ? 1.06 : (1.625 * n);
        break;
    case reduceXor:
    case reduceXnor:
        f.uops = (maxWidth <= 64) ? 2.0 : (2.5 * n);
        f.depLatencyCycles = (maxWidth <= 64) ? 3.0 : (3.0 + n);
        coreCycles = (maxWidth <= 64) ? 1.875 : (2.75 * n);
        break;
    case lt:
    case le:
    case gt:
    case ge:
    case add:
    case sub:
        // Carry-dependent serial chain scales super-linearly above 128b on scalar limbs.
        f.uops = (maxWidth <= 64) ? 1.5 : (2.5 * n);
        f.depLatencyCycles = (maxWidth <= 64) ? 1.0 : (2.0 * n);
        coreCycles = (maxWidth <= 64) ? 1.375 : (2.8125 * n);
        break;
    case mul:
        f.uops = (maxWidth <= 64) ? 2.0 : (3.0 * n * n);
        f.depLatencyCycles = (maxWidth <= 64) ? 3.0 : (3.0 * n);
        coreCycles = (maxWidth <= 64) ? 4.0 : (3.75 * n * n);
        break;
    case div:
    case mod:
        f.uops = (maxWidth <= 64) ? 6.0 : (8.0 * n * n);
        f.depLatencyCycles = (maxWidth <= 64) ? 18.0 : (16.0 * n * n);
        f.branchCount = 1;
        coreCycles = (maxWidth <= 64) ? 17.5 : (15.0 * n * n);
        break;
    case mux:
        f.uops = (maxWidth <= 64) ? 2.0 : (2.5 * n);
        f.depLatencyCycles = (maxWidth <= 64) ? 1.5 : (1.5 + 0.75 * n);
        coreCycles = (maxWidth <= 64) ? 1.75 : (2.25 * n);
        break;
    case sliceStatic:
        f.uops = (maxWidth <= 64) ? 1.0 : (2.0 * n);
        f.depLatencyCycles = (maxWidth <= 64) ? 1.0 : (1.0 + 0.5 * n);
        coreCycles = (maxWidth <= 64) ? 0.94 : (2.0 * n);
        break;
    case shl:
    case lShr:
    case aShr:
    case sliceDynamic:
        // Variable shifts on >64b _BitInt require multi-limb funnel shifts.
        f.uops = (maxWidth <= 64) ? 2.5 : (4.5 * n + 2.0);
        f.depLatencyCycles = (maxWidth <= 64) ? 2.0 : (3.0 * n + 2.0);
        coreCycles = (maxWidth <= 64) ? 2.25 : (4.375 * n + 2.5);
        break;
    case concat:
        // Post-P5D byte-aligned memcpy lowering eliminates wide _BitInt shift-trees;
        // scale gently with limb count and inputs without quadratic/spill blowup.
        f.uops = (maxWidth <= 64)
            ? (1.0 + 0.8 * static_cast<double>(f.inputCount))
            : (0.75 * std::min(n, 64.0) + 0.6 * static_cast<double>(std::min<std::uint16_t>(f.inputCount, 64)));
        f.depLatencyCycles = 1.0 + 0.35 * static_cast<double>(std::min<std::uint16_t>(f.inputCount, 16));
        coreCycles = (maxWidth <= 64)
            ? (0.75 + 0.5625 * static_cast<double>(f.inputCount))
            : (0.625 * std::min(n, 64.0) + 0.5 * static_cast<double>(std::min<std::uint16_t>(f.inputCount, 64)));
        f.limbCount = static_cast<std::uint16_t>(std::min<std::uint32_t>(limbs, 4u));
        break;
    case replicate:
        f.uops = 2.0 + 1.5 * n;
        f.depLatencyCycles = 2.0 + n;
        coreCycles = 1.875 + 1.375 * n;
        break;
    case arrayCreate:
        f.uops = 1.5 + 0.75 * static_cast<double>(f.inputCount);
        f.storeUops = static_cast<std::uint16_t>(std::min<std::uint16_t>(f.inputCount, 256));
        f.depLatencyCycles = 1.5;
        coreCycles = 1.25 + 0.625 * static_cast<double>(f.inputCount);
        break;
    case combArrayUpdate:
        f.variableIndex = true;
        f.uops = 4.0 + 1.5 * static_cast<double>(f.inputCount);
        f.loadUops = 1;
        f.storeUops = 1;
        f.depLatencyCycles = 4.0;
        coreCycles = 4.375 + 1.5 * static_cast<double>(f.inputCount);
        break;
    case registerReadPort:
    case latchReadPort:
        f.uops = (maxWidth <= 64) ? 1.0 : (1.0 + n);
        f.loadUops = static_cast<std::uint16_t>(std::min<std::uint32_t>(limbs, 64));
        f.depLatencyCycles = 4.0;
        coreCycles = (maxWidth <= 64) ? 2.75 : (2.75 + 1.0 * n);
        break;
    case sliceArray:
    case registerReadArrayPort: {
        // Array element read copies ONLY the element width (resWidth), NOT the whole backing array!
        const std::uint32_t elemW = (resWidth > 0) ? resWidth : maxWidth;
        const std::uint32_t elemLimbs = std::max<std::uint32_t>(1u, (elemW + 63u) / 64u);
        const double en = static_cast<double>(elemLimbs);
        f.width = elemW;
        f.limbCount = static_cast<std::uint16_t>(std::min<std::uint32_t>(elemLimbs, 65535u));
        f.wideArithmetic = (elemW > 64);
        f.variableIndex = true;
        f.uops = (elemW <= 64) ? 3.0 : (3.0 + 1.5 * en);
        f.loadUops = static_cast<std::uint16_t>(std::min<std::uint32_t>(elemLimbs, 64u));
        f.branchCount = 1;
        f.depLatencyCycles = 5.0;
        coreCycles = (elemW <= 64) ? 6.0 : (6.0 + 1.5 * en);
        break;
    }
    case sim::op::ctz:
        return estimateZen4IdiomCost(Zen4IdiomKind::Ctz, maxWidth, f.inputCount, priors);
    case sim::op::clz:
        return estimateZen4IdiomCost(Zen4IdiomKind::Clz, maxWidth, f.inputCount, priors);
    case sim::op::popcount:
        return estimateZen4IdiomCost(Zen4IdiomKind::Popcount, maxWidth, f.inputCount, priors);
    case sim::op::bitpack:
        return estimateZen4IdiomCost(Zen4IdiomKind::Bitpack, maxWidth, f.inputCount, priors);
    case sim::op::oneHotMux:
        return estimateZen4IdiomCost(Zen4IdiomKind::OneHotMux, maxWidth, f.inputCount > 0 ? f.inputCount - 1u : 1u, priors);
    case sim::op::edgeDetect:
        f.uops = 3.0;
        f.loadUops = 1;
        f.storeUops = 1;
        f.depLatencyCycles = 3.0;
        coreCycles = 3.75;
        break;
    case sim::op::registerWritePort:
        f.uops = (maxWidth <= 64) ? 4.0 : (4.0 + 1.5 * n);
        f.loadUops = 1;
        f.storeUops = static_cast<std::uint16_t>(std::min<std::uint32_t>(limbs, 64));
        f.branchCount = 1;
        f.depLatencyCycles = 4.0;
        coreCycles = (maxWidth <= 64) ? 5.25 : (5.25 + 1.75 * n);
        break;
    case sim::op::registerWriteMaskPort:
    case sim::op::latchWritePort:
        f.uops = (maxWidth <= 64) ? 6.0 : (6.0 + 2.0 * n);
        f.loadUops = 1;
        f.storeUops = static_cast<std::uint16_t>(std::min<std::uint32_t>(limbs, 64));
        f.branchCount = 1;
        f.depLatencyCycles = 5.0;
        coreCycles = (maxWidth <= 64) ? 8.125 : (8.125 + 2.25 * n);
        break;
    case sim::op::registerWriteArrayPort:
    case sim::op::registerWriteArrayMaskPort:
    case sim::op::registerFillPort:
        f.variableIndex = true;
        f.uops = (maxWidth <= 64) ? 8.0 : (8.0 + 2.5 * n);
        f.loadUops = 1;
        f.storeUops = static_cast<std::uint16_t>(std::min<std::uint32_t>(limbs, 64));
        f.branchCount = 1;
        f.depLatencyCycles = 6.0;
        coreCycles = (maxWidth <= 64) ? 11.875 : (11.875 + 2.5 * n);
        break;
    case grh::op::systemTask:
    case sim::op::systemTask: {
        // Guarded assertion/display/perf systemTask executes a cheap enable check on 99.9%+ of cycles;
        // never scale its cost by its dead formatting operand count (e.g. 2003 args -> 25k fake ticks!).
        f.externalEffect = true;
        f.fidelity = cost::CostFidelity::Unknown;
        f.uops = 8.0;
        f.depLatencyCycles = 6.0;
        f.branchCount = 1;
        coreCycles = 10.0;
        break;
    }
    case grh::op::dpicCall:
    case sim::op::dpicCall: {
        f.externalEffect = true;
        f.fidelity = cost::CostFidelity::Unknown;
        const double ins = static_cast<double>(std::min<std::uint16_t>(f.inputCount, 256));
        const double effLimbs = static_cast<double>(std::min<std::uint32_t>(limbs, 64));
        f.uops = 40.0 + 3.0 * ins + 2.0 * effLimbs;
        f.depLatencyCycles = 60.0 + 1.5 * ins;
        bool isHeavyTopDown = false;
        if (const auto attr = graph.opAttrRange(operation).find("targetImportSymbol")) {
            const auto sym = attr->value().asString();
            if (sym.find("topdown_") != std::string_view::npos || sym.find("difftest_") != std::string_view::npos)
                isHeavyTopDown = true;
        }
        // Post-P5D memcpy DPI packing eliminates wide _BitInt shift-tree overhead; keep bounded <= 4000 cyc.
        coreCycles = 120.0 + (isHeavyTopDown ? 8.0 : 3.0) * ins + (isHeavyTopDown ? 4.0 : 2.0) * effLimbs;
        coreCycles = std::min(coreCycles, 4000.0);
        break;
    }
    default: {
        const auto est = estimateEmissionSize(kind, maxWidth);
        f.fidelity = cost::CostFidelity::Approximate;
        f.uops = est ? static_cast<double>(*est) : (2.0 + n);
        f.depLatencyCycles = est ? std::min(16.0, 0.75 * static_cast<double>(*est)) : (2.0 + 0.5 * n);
        coreCycles = est ? (1.0625 * static_cast<double>(*est)) : (1.875 + 0.75 * n);
        break;
    }
    }
    f.bodyTicks = coreCycles * chi;
    // Wide >256b _BitInt operations emit multi-limb loadBitIntLimb / stack-spill loops;
    // use f.limbCount (which equals element limbs for sliceArray/registerReadArrayPort!).
    if (f.limbCount > 4 && !f.externalEffect)
        f.bodyTicks += 1.2 * chi * static_cast<double>(std::min<std::uint16_t>(f.limbCount, 64) - 4);
    if (resWidth > 256 && !f.externalEffect && kind != concat)
        f.bodyTicks += 0.6 * chi * static_cast<double>(std::min<std::uint32_t>(resWidth / 64u, 64u));
    return f;
}

OpCostFeatures estimateZen4IdiomCost(Zen4IdiomKind kind, std::uint32_t width,
                                     std::uint32_t elementCount,
                                     const cost::HwCostPriors& priors) noexcept
{
    OpCostFeatures f;
    f.width = width;
    const std::uint32_t limbs = std::max<std::uint32_t>(1, (width + 63u) / 64u);
    f.limbCount = static_cast<std::uint16_t>(std::min<std::uint32_t>(limbs, 65535));
    f.inputCount = static_cast<std::uint16_t>(std::min<std::uint32_t>(std::max<std::uint32_t>(1, elementCount), 65535));
    f.wideArithmetic = (width > 64);
    f.fidelity = cost::CostFidelity::Derived;

    const double chi = std::clamp(priors.coreToTscRatio, 0.25, 2.0);
    const double n = static_cast<double>(limbs);
    const double elems = static_cast<double>(std::max<std::uint32_t>(1, elementCount));
    double coreCycles = 1.0;

    switch (kind) {
    case Zen4IdiomKind::Ctz:
    case Zen4IdiomKind::Clz:
        // Zen-4 tzcnt/lzcnt: 1 uop, 3c latency for <=64b; branchless limb scan for >64b.
        f.uops = (width <= 64) ? 1.5 : (2.5 * n + 1.0);
        f.depLatencyCycles = (width <= 64) ? 3.0 : (3.0 + 1.5 * n);
        coreCycles = (width <= 64) ? 2.2 : (2.2 + 2.0 * (n - 1.0));
        break;
    case Zen4IdiomKind::Popcount:
        // Zen-4 popcnt: 1 uop, 3c latency for <=64b; n popcnt + add tree for >64b.
        f.uops = (width <= 64) ? 1.0 : (2.0 * n);
        f.depLatencyCycles = (width <= 64) ? 3.0 : (3.0 + std::ceil(std::log2(n + 1.0)));
        coreCycles = (width <= 64) ? 1.8 : (1.8 * n + 0.5 * (n - 1.0));
        break;
    case Zen4IdiomKind::Bitpack:
        // Scattered discrete bit packing costs ~2 ALU uops (shift + OR) per element.
        // Explicitly priced so callers never emit uncosted scattered bitpacks!
        f.uops = 2.0 * elems;
        f.depLatencyCycles = std::min(elems, 2.0 * std::ceil(std::log2(elems + 1.0)));
        coreCycles = 0.85 * elems + 0.5 * n;
        break;
    case Zen4IdiomKind::OneHotMux:
        // Proven-exclusive decoded oneHotMux: ctzg + L1 LUT/array load + optional zero guard.
        f.uops = (width <= 64) ? 4.0 : (3.0 + 2.0 * n);
        f.loadUops = static_cast<std::uint16_t>(std::min<std::uint32_t>(limbs, 64));
        f.depLatencyCycles = 7.0;
        coreCycles = (width <= 64) ? 5.5 : (5.5 + 1.5 * (n - 1.0));
        break;
    case Zen4IdiomKind::Blsi:
        // BMI1 blsi (x & -x): 1 uop, 1c latency for <=64b.
        f.uops = (width <= 64) ? 1.0 : (2.0 * n);
        f.depLatencyCycles = (width <= 64) ? 1.0 : (2.0 * n);
        coreCycles = (width <= 64) ? 0.8 : (1.8 * n);
        break;
    case Zen4IdiomKind::DecodeShift:
        // 1ULL << idx: 1 uop, 1c latency for <=64b.
        f.uops = (width <= 64) ? 1.5 : (2.5 * n);
        f.depLatencyCycles = (width <= 64) ? 1.5 : (2.5 * n);
        coreCycles = (width <= 64) ? 1.0 : (2.2 * n);
        break;
    case Zen4IdiomKind::BroadcastMul:
        // zext(x) * factor: 1 imul uop, 3c latency for <=64b.
        f.uops = (width <= 64) ? 1.5 : (2.0 * n);
        f.depLatencyCycles = (width <= 64) ? 3.0 : (3.0 + n);
        coreCycles = (width <= 64) ? 2.2 : (2.5 * n);
        break;
    }
    f.bodyTicks = coreCycles * chi;
    return f;
}

} // namespace wolvrix::lib::transform::guide
