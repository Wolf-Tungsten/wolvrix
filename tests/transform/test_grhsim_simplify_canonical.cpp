#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/equivalence.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace transform = wolvrix::lib::transform;
namespace simplify = transform::simplify;

void require(bool condition, std::string_view message)
{
    if (!condition) throw std::runtime_error(std::string(message));
}

bool runPass(Design& design, std::string_view name, std::initializer_list<std::string_view> extra = {},
             std::optional<bool> keepDeclared = std::nullopt)
{
    std::vector<std::string_view> args;
    if (name != "grh.verify") args.push_back("-threads=4");
    args.insert(args.end(), extra.begin(), extra.end());
    std::string error;
    auto pass = transform::makePass(name, args, error);
    require(static_cast<bool>(pass), error);
    PassManager manager;
    manager.options().keepDeclaredSymbols = keepDeclared;
    manager.addPass(std::move(pass));
    PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    if (!result.success) {
        for (const auto& msg : diagnostics.messages())
            std::cerr << msg.context << ": " << msg.message << '\n';
        throw std::runtime_error("Pass failed: " + std::string(name));
    }
    return result.changed;
}

ValueId addInput(Graph& g, std::string_view name, int32_t width, bool isSigned = false,
                 LogicDomain domain = LogicDomain::TwoState)
{
    const auto v = g.createValue(g.internSymbol(name), {ValueType::Logic, width, isSigned, domain, {}});
    g.bindInputPort(name, v);
    return v;
}

void addOutput(Graph& g, std::string_view name, ValueId v)
{
    g.bindOutputPort(name, v);
}

ValueId addConst(Graph& g, int32_t width, std::string_view lit, bool isSigned = false)
{
    const auto op = g.createTemporaryOperation(grh::op::constant);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, isSigned, LogicDomain::TwoState, {}});
    g.addResult(op, v);
    g.setAttr(op, "constValue", std::string(lit));
    return v;
}

ValueId addOpSpan(Graph& g, OperationKind kind, int32_t width, std::span<const ValueId> args, bool isSigned = false,
                  LogicDomain domain = LogicDomain::TwoState)
{
    const auto op = g.createTemporaryOperation(kind);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, isSigned, domain, {}});
    for (const auto arg : args) g.addOperand(op, arg);
    g.addResult(op, v);
    return v;
}

ValueId addOp(Graph& g, OperationKind kind, int32_t width, std::initializer_list<ValueId> args, bool isSigned = false,
              LogicDomain domain = LogicDomain::TwoState)
{
    const auto op = g.createTemporaryOperation(kind);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, isSigned, domain, {}});
    for (const auto a : args) g.addOperand(op, a);
    g.addResult(op, v);
    return v;
}

std::size_t countKind(const Graph& g, OperationKind kind)
{
    return static_cast<std::size_t>(std::ranges::count_if(g.operations(), [&](OperationId op) {
        return g.opKind(op) == kind;
    }));
}

void buildBooleanIdentities(Design& d)
{
    auto& g = d.createGraph("dut");
    d.markAsTop("dut");
    const auto a = addInput(g, "a", 1);
    const auto b = addInput(g, "b", 1);
    const auto c = addInput(g, "c", 1);
    const auto zero = addConst(g, 1, "1'h0");
    const auto one = addConst(g, 1, "1'h1");

    // 1. eq(a, 0) merged with ~a via canonical + commutative share.
    const auto eq0 = addOp(g, grh::op::eq, 1, {a, zero});
    const auto invA = addOp(g, grh::op::bitNot, 1, {a});
    const auto ne1 = addOp(g, grh::op::ne, 1, {a, one});
    const auto lnotA = addOp(g, grh::op::logicNot, 1, {a});
    const auto mergeInv = addOp(g, grh::op::bitAnd, 1, {
        addOp(g, grh::op::bitAnd, 1, {eq0, invA}),
        addOp(g, grh::op::bitAnd, 1, {ne1, lnotA}),
    });
    g.bindOutputPort("inv_merged", mergeInv);

    // 2. Double negation, eq(b, 1), ne(b, 0) -> b.
    const auto dblNot = addOp(g, grh::op::bitNot, 1, {addOp(g, grh::op::bitNot, 1, {b})});
    const auto eq1 = addOp(g, grh::op::eq, 1, {b, one});
    const auto ne0 = addOp(g, grh::op::ne, 1, {b, zero});
    g.bindOutputPort("ident_b", addOp(g, grh::op::bitOr, 1, {dblNot, addOp(g, grh::op::bitAnd, 1, {eq1, ne0})}));

    // 3. Complement & absorption: a & ~a -> 0, a | ~a -> 1, a ^ ~a -> 1, a & (~a | b) -> a & b, a | (a & b) -> a.
    g.bindOutputPort("and_comp", addOp(g, grh::op::bitAnd, 1, {a, addOp(g, grh::op::bitNot, 1, {a})}));
    g.bindOutputPort("or_comp", addOp(g, grh::op::bitOr, 1, {a, addOp(g, grh::op::bitNot, 1, {a})}));
    g.bindOutputPort("xor_self", addOp(g, grh::op::bitXor, 1, {a, a}));
    g.bindOutputPort("xor_comp", addOp(g, grh::op::bitXor, 1, {a, addOp(g, grh::op::bitNot, 1, {a})}));
    g.bindOutputPort("absorb_1", addOp(g, grh::op::bitAnd, 1, {a, addOp(g, grh::op::bitOr, 1, {a, b})}));
    g.bindOutputPort("absorb_2", addOp(g, grh::op::bitAnd, 1, {a, addOp(g, grh::op::bitOr, 1, {addOp(g, grh::op::bitNot, 1, {a}), b})}));
    g.bindOutputPort("absorb_3", addOp(g, grh::op::bitOr, 1, {a, addOp(g, grh::op::bitAnd, 1, {addOp(g, grh::op::bitNot, 1, {a}), b})}));

    // 4. Commutative CSE: (a & b) ^ (b & a) -> 0.
    const auto ab = addOp(g, grh::op::bitAnd, 1, {a, b});
    const auto ba = addOp(g, grh::op::bitAnd, 1, {b, a});
    g.bindOutputPort("comm_zero", addOp(g, grh::op::bitXor, 1, {ab, ba}));

    // 5. mux(~c, a, b) normalized + control-fact pruning WITHOUT mutating a shared sub-mux.
    const auto sharedSub = addOp(g, grh::op::mux, 1, {c, a, b});
    g.bindOutputPort("shared_sub", sharedSub); // Shared external user!
    const auto outerMux = addOp(g, grh::op::mux, 1, {c, sharedSub, zero});
    g.bindOutputPort("pruned_outer", outerMux);
    const auto invMux = addOp(g, grh::op::mux, 1, {addOp(g, grh::op::bitNot, 1, {c}), a, b});
    g.bindOutputPort("inv_mux", invMux);
}

void testCanonicalAndDifferential()
{
    Design reference;
    buildBooleanIdentities(reference);
    runPass(reference, "grhsim-simplify-import");

    Design optimized;
    buildBooleanIdentities(optimized);
    runPass(optimized, "grhsim-simplify-import");
    runPass(optimized, "grhsim-simplify-canonical");
    runPass(optimized, "grhsim-simplify-share");
    runPass(optimized, "grhsim-simplify-fold");
    runPass(optimized, "grhsim-simplify-verify");
    runPass(optimized, "grh.verify");

    const auto& gRef = *reference.findGraph("dut");
    const auto& gOpt = *optimized.findGraph("dut");
    const auto diff = simplify::verifyDifferentialEquivalence(gRef, gOpt);
    require(diff.proven(), "Canonicalized graph must be bit-exact equivalent: " + diff.reason);

    // Check structural contractions actually happened!
    require(countKind(gOpt, grh::op::eq) == 0 && countKind(gOpt, grh::op::ne) == 0 &&
            countKind(gOpt, grh::op::logicNot) == 0,
            "1-bit eq/ne/logicNot should have canonicalized away");
    require(countKind(gOpt, grh::op::bitNot) <= 1,
            "Duplicate ~a / eq(a,0) / ne(a,1) / !a should collapse to <= 1 bitNot");
    require(gOpt.operations().size() < gRef.operations().size(),
            "Canonicalization must reduce operation count");
}

void testEventFireTreeProtection()
{
    Design d;
    auto& g = d.createGraph("fire_dut");
    d.markAsTop("fire_dut");
    const auto clk1 = addInput(g, "clk1", 1);
    const auto clk2 = addInput(g, "clk2", 1);
    const auto din = addInput(g, "din", 8);
    const auto reg = g.createOperation(grh::op::registerDecl, g.internSymbol("r"));
    grh::setStateLogicalType(g, reg, {ValueType::Logic, 8, false, LogicDomain::TwoState, {}});

    // Write port with two edges (produces canonical fire OR tree after import).
    const auto wr = g.createTemporaryOperation(grh::op::registerWritePort);
    g.setAttr(wr, "regSymbol", std::string("r"));
    g.setAttr(wr, "writerOrder", int64_t{0});
    g.setAttr(wr, "eventEdge", std::vector<std::string>{"posedge", "posedge"});
    g.addOperand(wr, addConst(g, 1, "1'h1"));
    g.addOperand(wr, din);
    g.addOperand(wr, clk1);
    g.addOperand(wr, clk2);

    const auto rd = g.createTemporaryOperation(grh::op::registerReadPort);
    g.setAttr(rd, "regSymbol", std::string("r"));
    const auto q = g.createTemporaryValue({ValueType::Logic, 8, false, LogicDomain::TwoState, {}});
    g.addResult(rd, q);
    g.bindOutputPort("q", q);

    runPass(d, "grhsim-simplify-import");
    runPass(d, "grhsim-simplify-normalize");

    // Inject a reversed-order data OR over the two edgeDetect pulses BEFORE canonical + share!
    std::vector<ValueId> pulses;
    for (const auto op : g.operations())
        if (g.opKind(op) == sim::op::edgeDetect) pulses.push_back(g.opResults(op).front());
    require(pulses.size() == 2, "Expected 2 edge detectors");
    const auto revDataOr = addOp(g, grh::op::bitOr, 1, {pulses[1], pulses[0]});
    g.bindOutputPort("data_or", revDataOr);

    runPass(d, "grhsim-simplify-canonical");
    runPass(d, "grhsim-simplify-share");
    runPass(d, "grhsim-simplify-fold");
    // verifyFire() must STILL PASS!
    runPass(d, "grhsim-simplify-verify");
}

void testFourStateAndSignedNegativeSafety()
{
    Design d;
    auto& g = d.createGraph("neg_dut");
    d.markAsTop("neg_dut");
    const auto a4 = addInput(g, "a4", 1, false, LogicDomain::FourState);
    const auto zero4Op = g.createTemporaryOperation(grh::op::constant);
    const auto zero4 = g.createTemporaryValue({ValueType::Logic, 1, false, LogicDomain::FourState, {}});
    g.addResult(zero4Op, zero4);
    g.setAttr(zero4Op, "constValue", std::string("1'h0"));
    const auto eq4 = addOp(g, grh::op::eq, 1, {a4, zero4}, false, LogicDomain::FourState);
    g.bindOutputPort("o4", eq4);

    const auto s1 = addInput(g, "s1", 1, true, LogicDomain::TwoState);
    const auto sZeroOp = g.createTemporaryOperation(grh::op::constant);
    const auto sZero = g.createTemporaryValue({ValueType::Logic, 1, true, LogicDomain::TwoState, {}});
    g.addResult(sZeroOp, sZero);
    g.setAttr(sZeroOp, "constValue", std::string("1'h0"));
    const auto eqSigned = addOp(g, grh::op::eq, 1, {s1, sZero}, false, LogicDomain::TwoState);
    g.bindOutputPort("os", eqSigned);

    runPass(d, "grhsim-simplify-import");
    runPass(d, "grhsim-simplify-canonical");
    runPass(d, "grhsim-simplify-verify");

    require(g.opKind(g.valueDef(eq4)) == grh::op::eq, "Four-state eq must NOT be rewritten");
    require(g.opKind(g.valueDef(eqSigned)) == grh::op::eq, "Signed 1-bit eq must NOT be rewritten");
}

void testWave44CanonicalAndPriorityBalance()
{
    auto build = [](Design& d) {
        auto& g = d.createGraph("w44_dut");
        d.markAsTop("w44_dut");
        const auto x = addInput(g, "x", 8);
        const auto u = addInput(g, "u", 8);
        const auto v = addInput(g, "v", 8);
        const auto c1 = addInput(g, "c1", 1);
        const auto c2 = addInput(g, "c2", 1);
        const auto conds = addInput(g, "conds", 24);

        // 1. Complementary absorption: (u & x) | (~u & x) -> x
        const auto notU = addOp(g, grh::op::bitNot, 8, {u});
        const auto ux = addOp(g, grh::op::bitAnd, 8, {u, x});
        const auto nux = addOp(g, grh::op::bitAnd, 8, {notU, x});
        g.bindOutputPort("o_comp_abs", addOp(g, grh::op::bitOr, 8, {ux, nux}));

        // 2. Single-use distributivity: (u & x) | (v & x) -> (u | v) & x
        const auto ux2 = addOp(g, grh::op::bitAnd, 8, {u, x});
        const auto vx2 = addOp(g, grh::op::bitAnd, 8, {v, x});
        g.bindOutputPort("o_distrib", addOp(g, grh::op::bitOr, 8, {ux2, vx2}));

        // 3. Chained constant mask: (x & 0x3f) & 0x0f -> x & 0x0f
        const auto m1 = addOp(g, grh::op::bitAnd, 8, {x, addConst(g, 8, "8'h3f")});
        g.bindOutputPort("o_mask_chain", addOp(g, grh::op::bitAnd, 8, {m1, addConst(g, 8, "8'h0f")}));

        // 4. Shared-arm nested mux: mux(c1, mux(c2, u, v), v) -> mux(c1 & c2, u, v)
        const auto innerM = addOp(g, grh::op::mux, 8, {c2, u, v});
        g.bindOutputPort("o_nested_mux", addOp(g, grh::op::mux, 8, {c1, innerM, v}));

        // 5a. 24-deep unsigned constant priority encoder (<= 31):
        //     mux(conds[0], 0, mux(conds[1], 1, ... mux(conds[23], 23, 24)))
        //     Must be preserved in serial form for Stage-2 LocalPriorityCtz -> tzcnt!
        auto sliceBit = [&](ValueId vec, int idx) {
            const auto slOp = g.createTemporaryOperation(grh::op::sliceStatic);
            const auto bit = g.createTemporaryValue({ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
            g.addOperand(slOp, vec);
            g.addResult(slOp, bit);
            g.setAttr(slOp, "sliceStart", int64_t{idx});
            g.setAttr(slOp, "sliceEnd", int64_t{idx});
            return bit;
        };
        ValueId curConst24 = addConst(g, 8, "8'h18");
        for (int i = 23; i >= 0; --i) {
            curConst24 = addOp(g, grh::op::mux, 8, {sliceBit(conds, i), addConst(g, 8, "8'd" + std::to_string(i)), curConst24});
        }
        g.bindOutputPort("o_prio24_const", curConst24);

        // 5b. 16-deep non-constant data-mux priority chain: MUST be tree-balanced!
        ValueId curData16 = u;
        for (int i = 15; i >= 0; --i) {
            const auto arm = addOp(g, grh::op::bitXor, 8, {x, addConst(g, 8, "8'd" + std::to_string(i))});
            curData16 = addOp(g, grh::op::mux, 8, {sliceBit(conds, i), arm, curData16});
        }
        g.bindOutputPort("o_prio16_data", curData16);

        // 5c. 34-deep (> 31) constant priority encoder: MUST still be tree-balanced!
        const auto conds34 = addInput(g, "conds34", 34);
        ValueId curConst34 = addConst(g, 8, "8'd34");
        for (int i = 33; i >= 0; --i) {
            curConst34 = addOp(g, grh::op::mux, 8, {sliceBit(conds34, i), addConst(g, 8, "8'd" + std::to_string(i)), curConst34});
        }
        g.bindOutputPort("o_prio34_const", curConst34);
    };

    Design ref, opt, optDefault;
    build(ref);
    build(opt);
    build(optDefault);
    runPass(ref, "grhsim-simplify-import");
    runPass(ref, "grhsim-simplify-normalize");
    runPass(opt, "grhsim-simplify-import");
    runPass(opt, "grhsim-simplify-normalize");
    runPass(opt, "grhsim-simplify-canonical", {"-balance-mux=1"});
    runPass(opt, "grhsim-simplify-verify");

    runPass(optDefault, "grhsim-simplify-import");
    runPass(optDefault, "grhsim-simplify-normalize");
    runPass(optDefault, "grhsim-simplify-canonical");
    runPass(optDefault, "grhsim-simplify-verify");

    auto muxDepthOf = [](const Graph& g, ValueId root) {
        auto rec = [&](auto& self, ValueId v) -> int {
            const auto def = g.valueDef(v);
            if (!def) return 0;
            int best = 0;
            for (const auto a : g.opOperands(def))
                best = std::max(best, self(self, a));
            return best + (g.opKind(def) == grh::op::mux ? 1 : 0);
        };
        return rec(rec, root);
    };
    auto findOut = [](const Graph& g, std::string_view name) -> ValueId {
        for (const auto& p : g.outputPorts())
            if (p.name == name) return p.value;
        throw std::runtime_error("missing output port " + std::string(name));
    };
    auto* optG = opt.findGraph("w44_dut");
    auto* defG = optDefault.findGraph("w44_dut");
    const int dConst24 = muxDepthOf(*optG, findOut(*optG, "o_prio24_const"));
    const int dData16 = muxDepthOf(*optG, findOut(*optG, "o_prio16_data"));
    const int dConst34 = muxDepthOf(*optG, findOut(*optG, "o_prio34_const"));
    require(dConst24 == 24, "Expected <=31 constant priority chain preserved serial (depth 24), got " + std::to_string(dConst24));
    require(dData16 <= 6, "Expected balanced 16-way data priority mux depth <= 6, got " + std::to_string(dData16));
    require(dConst34 <= 8, "Expected balanced 34-way (>31) priority mux depth <= 8, got " + std::to_string(dConst34));

    // Wave 5.0 default: balance-mux=0 preserves serial chains (zero extra OR-tree expansion on 8T).
    const int defData16 = muxDepthOf(*defG, findOut(*defG, "o_prio16_data"));
    require(defData16 == 16, "Expected default balance-mux=0 to preserve 16-deep serial data chain, got " + std::to_string(defData16));

    const auto proof = simplify::verifyDifferentialEquivalence(*ref.findGraph("w44_dut"), *optG, 1024, 0x9988776655443322ULL);
    require(proof.proven(), "Wave 4.4 canonical/balance differential proof failed: " + proof.reason);
    const auto proofDef = simplify::verifyDifferentialEquivalence(*ref.findGraph("w44_dut"), *defG, 1024, 0x1122334455667788ULL);
    require(proofDef.proven(), "Wave 5.0 default canonical differential proof failed: " + proofDef.reason);
}

void testNestedSelfHoldExtraction()
{
    // R-06a: Single unmasked writer with nested mux holding current state:
    //   r <= mux(c1, d1, mux(c2, d2, r))
    // Must peel the self-hold leaf `r` into active enable `c1 | c2` and data `mux(c1, d1, d2)`!
    Design d;
    auto& g = d.createGraph("nested_hold_dut");
    d.markAsTop("nested_hold_dut");
    const auto clk = addInput(g, "clk", 1);
    const auto c1 = addInput(g, "c1", 1);
    const auto c2 = addInput(g, "c2", 1);
    const auto d1 = addInput(g, "d1", 16);
    const auto d2 = addInput(g, "d2", 16);

    const auto reg = g.createOperation(grh::op::registerDecl, g.internSymbol("r"));
    grh::setStateLogicalType(g, reg, {ValueType::Logic, 16, false, LogicDomain::TwoState, {}});

    const auto rd = g.createTemporaryOperation(grh::op::registerReadPort);
    g.setAttr(rd, "regSymbol", std::string("r"));
    const auto q = g.createTemporaryValue({ValueType::Logic, 16, false, LogicDomain::TwoState, {}});
    g.addResult(rd, q);
    g.bindOutputPort("q", q);

    const auto inner = addOp(g, grh::op::mux, 16, {c2, d2, q});
    const auto outer = addOp(g, grh::op::mux, 16, {c1, d1, inner});

    const auto wr = g.createTemporaryOperation(grh::op::registerWritePort);
    g.setAttr(wr, "regSymbol", std::string("r"));
    g.setAttr(wr, "writerOrder", int64_t{0});
    g.setAttr(wr, "eventEdge", std::vector<std::string>{"posedge"});
    g.addOperand(wr, addConst(g, 1, "1'h1"));
    g.addOperand(wr, outer);
    g.addOperand(wr, clk);

    runPass(d, "grhsim-simplify-import");
    runPass(d, "grhsim-simplify-normalize");
    runPass(d, "grhsim-simplify-state", {}, false);
    runPass(d, "grhsim-simplify-fold", {}, false);
    runPass(d, "grhsim-simplify-verify", {}, false);

    // After R-06a nestedHold extraction, the write enable must no longer be constant 1,
    // and only 1 data mux (mux(c1, d1, d2)) should remain!
    require(countKind(g, grh::op::mux) == 1,
            "Expected nested self-hold to collapse 2 data muxes -> 1, got " +
            std::to_string(countKind(g, grh::op::mux)));
    bool checkedWriter = false;
    for (const auto opId : g.operations()) {
        if (g.opKind(opId) == sim::op::registerWritePort) {
            const auto enDef = g.valueDef(g.opOperands(opId)[1]);
            require(enDef && g.opKind(enDef) != grh::op::constant,
                    "Expected nested self-hold to hoist non-constant write enable");
            checkedWriter = true;
        }
    }
    require(checkedWriter, "Expected registerWritePort to survive");
}

void testPhase8Wave81()
{
    using namespace wolvrix::lib::transform::simplify;

    // 1. P8B.2c: Bipartite decoder rectangle factorization (32 products -> 2 classes + 1 residual)
    {
        Design origDesign;
        auto& og = origDesign.createGraph("p8_factor");
        origDesign.markAsTop("p8_factor");
        std::vector<ValueId> ps, as, bs;
        for (int i = 0; i < 8; ++i) ps.push_back(addInput(og, "p" + std::to_string(i), 1));
        for (int i = 0; i < 2; ++i) as.push_back(addInput(og, "a" + std::to_string(i), 1));
        for (int i = 0; i < 2; ++i) bs.push_back(addInput(og, "b" + std::to_string(i), 1));
        const auto resid = addInput(og, "resid", 1);

        // Class 0: p0..p3 paired with {(a0,b0), (a0,b1), (a1,b0), (a1,b1)} -> 16 products
        // Class 1: p4..p7 paired with {(a0,b0), (a1,b1)} -> 8 products
        // Total = 24 products + 1 residual = 25 1-bit leaves
        std::vector<ValueId> leaves;
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 2; ++j) {
                for (int k = 0; k < 2; ++k) {
                    const auto ab = addOp(og, grh::op::bitAnd, 1, {as[j], bs[k]});
                    leaves.push_back(addOp(og, grh::op::bitAnd, 1, {ps[i], ab}));
                }
            }
        }
        for (int i = 4; i < 8; ++i) {
            const auto q0 = addOp(og, grh::op::bitAnd, 1, {as[0], bs[0]});
            const auto q1 = addOp(og, grh::op::bitAnd, 1, {as[1], bs[1]});
            leaves.push_back(addOp(og, grh::op::bitAnd, 1, {ps[i], q0}));
            leaves.push_back(addOp(og, grh::op::bitAnd, 1, {ps[i], q1}));
        }
        leaves.push_back(resid);
        const auto cat = addOpSpan(og, grh::op::concat, static_cast<int32_t>(leaves.size()), leaves);
        const auto out = addOp(og, grh::op::reduceOr, 1, {cat});
        addOutput(og, "hit", out);

        runPass(origDesign, "grhsim-simplify-import");
        runPass(origDesign, "grhsim-simplify-normalize");
        auto beforeDesign = origDesign.clone();
        const std::size_t opsBefore = og.operations().size();

        // Negative certificate check: corrupt certificate must be rejected.
        PredicateRectangleCertificate badCert;
        badCert.originalRoot = out;
        badCert.classes.push_back({{ps[0]}, {{as[0], bs[0]}}});
        require(verifyPredicateRectangleCertificate(og, badCert).rejected(),
                "Corrupted predicate rectangle certificate must be rejected");

        runPass(origDesign, "grhsim-simplify-p8-factor",
                {"-min-products=16", "-min-net-removed=4", "-min-saving-percent=10"});
        runPass(origDesign, "grhsim-simplify-verify", {}, false);
        require(countKind(og, grh::op::concat) == 0,
                "Expected P8B.2c to eliminate decoder concat");
        require(og.operations().size() < opsBefore,
                "Expected P8B.2c to strictly reduce op count");
        const auto diff = verifyDifferentialEquivalence(
            *beforeDesign.findGraph("p8_factor"), og, 512, 0x12345678ULL, 13);
        require(diff.proven(), "P8B.2c differential equivalence failed: " + diff.reason);
    }

    // 2. P8B.2b: Unsigned unit intervals + signed rejection + histogram preservation
    {
        Design d;
        auto& g = d.createGraph("p8_interval");
        d.markAsTop("p8_interval");
        const auto x = addInput(g, "x", 4);
        const auto sx = addInput(g, "sx", 4, true);
        const auto c5 = addConst(g, 4, "4'h5");
        const auto c6 = addConst(g, 4, "4'h6");
        const auto sc5 = addConst(g, 4, "4'h5", true);
        const auto sc6 = addConst(g, 4, "4'h6", true);

        const auto uUnit = addOp(g, grh::op::bitAnd, 1,
            {addOp(g, grh::op::ge, 1, {x, c5}), addOp(g, grh::op::lt, 1, {x, c6})});
        const auto sUnit = addOp(g, grh::op::bitAnd, 1,
            {addOp(g, grh::op::ge, 1, {sx, sc5}), addOp(g, grh::op::lt, 1, {sx, sc6})});
        addOutput(g, "u_out", uUnit);
        addOutput(g, "s_out", sUnit);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        auto before = d.clone();

        runPass(d, "grhsim-simplify-p8-interval", {"-unit=1", "-modular=0", "-preserve-histogram=1"});
        runPass(d, "grhsim-simplify-verify", {}, false);
        require(countKind(g, grh::op::eq) == 1,
                "Expected unsigned [5,6) to fold to 1 eq, signed untouched");
        require(countKind(g, grh::op::ge) == 1 && countKind(g, grh::op::lt) == 1,
                "Expected signed [5,6) ge/lt to remain untouched");
        const auto diff = verifyDifferentialEquivalence(
            *before.findGraph("p8_interval"), g, 256, 0x99887766ULL, 8);
        require(diff.proven(), "P8B.2b differential equivalence failed: " + diff.reason);
    }

    // 3. P8B.2a: mustBeNonzero + composite implication ((a|b)&(a&c) -> a&c, (a|b)&~a -> b&~a) + 3->2 mux factor
    {
        Design d;
        auto& g = d.createGraph("p8_bool");
        d.markAsTop("p8_bool");
        const auto a = addInput(g, "a", 1);
        const auto b = addInput(g, "b", 1);
        const auto c = addInput(g, "c", 1);
        const auto dd = addInput(g, "d", 1);
        const auto x = addInput(g, "x", 8);
        const auto y = addInput(g, "y", 8);
        const auto z = addInput(g, "z", 8);
        const auto idx3 = addInput(g, "idx3", 3);
        const auto idx4 = addInput(g, "idx4", 4);

        const auto one8 = addConst(g, 8, "8'h1");
        const auto ff8 = addConst(g, 8, "8'hff");
        const auto safeShl = addOp(g, grh::op::shl, 8, {one8, idx3});
        const auto unsafeShl = addOp(g, grh::op::shl, 8, {one8, idx4});
        const auto maskSafe = addOp(g, grh::op::mux, 8, {a, ff8, safeShl});
        const auto nzSafe = addOp(g, grh::op::reduceOr, 1, {maskSafe});
        const auto nzUnsafe = addOp(g, grh::op::reduceOr, 1, {unsafeShl});

        const auto aOrB = addOp(g, grh::op::bitOr, 1, {a, b});
        const auto aAndC = addOp(g, grh::op::bitAnd, 1, {a, c});
        const auto absorbed = addOp(g, grh::op::bitAnd, 1, {aOrB, aAndC});

        const auto notA = addOp(g, grh::op::bitNot, 1, {a});
        const auto disjCancel = addOp(g, grh::op::bitAnd, 1, {aOrB, notA});

        const auto m1 = addOp(g, grh::op::mux, 8, {dd, x, y});
        const auto m2 = addOp(g, grh::op::mux, 8, {dd, x, z});
        const auto muxFact = addOp(g, grh::op::mux, 8, {c, m1, m2});

        addOutput(g, "nz_safe", nzSafe);
        addOutput(g, "nz_unsafe", nzUnsafe);
        addOutput(g, "absorbed", absorbed);
        addOutput(g, "disj_cancel", disjCancel);
        addOutput(g, "mux_fact", muxFact);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        auto before = d.clone();

        require(proveMustBeNonzero(g, maskSafe).proven(),
                "mux(a, 8'hff, 8'h1 << idx3) must be proven nonzero");
        require(!proveMustBeNonzero(g, unsafeShl).proven(),
                "8'h1 << idx4 can shift out of 8 bits and must NOT be proven nonzero");

        runPass(d, "grhsim-simplify-p8-boolean");
        runPass(d, "grhsim-simplify-verify", {}, false);

        require(countKind(g, grh::op::reduceOr) == 1,
                "Expected nz_safe reduceOr to fold to constant 1, leaving only nz_unsafe");
        require(countKind(g, grh::op::mux) == 2,
                "Expected 3->2 mux factoring + dead maskSafe mux elimination (2 factored muxes remaining)");
        const auto diff = verifyDifferentialEquivalence(
            *before.findGraph("p8_bool"), g, 512, 0xCAFEBABEULL, 11);
        require(diff.proven(), "P8B.2a differential equivalence failed: " + diff.reason);
    }

    // 4. P8B.2b histogram preservation: 4-bin unit-interval bank feeding 64b registerWritePorts stays preserved!
    {
        Design d;
        auto& g = d.createGraph("p8_hist_preserve");
        d.markAsTop("p8_hist_preserve");
        const auto clk = addInput(g, "clk", 1);
        const auto x = addInput(g, "x", 4);
        const auto en = addInput(g, "en", 1);
        const auto one64 = addConst(g, 64, "64'h1");
        for (int i = 0; i < 4; ++i) {
            const auto name = "cnt" + std::to_string(i);
            const auto reg = g.createOperation(grh::op::registerDecl, g.internSymbol(name));
            grh::setStateLogicalType(g, reg, {ValueType::Logic, 64, false, LogicDomain::TwoState, {}});
            const auto rd = g.createTemporaryOperation(grh::op::registerReadPort);
            g.setAttr(rd, "regSymbol", name);
            const auto q = g.createTemporaryValue({ValueType::Logic, 64, false, LogicDomain::TwoState, {}});
            g.addResult(rd, q);
            const auto lo = addConst(g, 4, "4'h" + std::to_string(i));
            const auto hi = addConst(g, 4, "4'h" + std::to_string(i + 1));
            const auto hit = addOp(g, grh::op::bitAnd, 1,
                {addOp(g, grh::op::ge, 1, {x, lo}), addOp(g, grh::op::lt, 1, {x, hi})});
            const auto fireEn = addOp(g, grh::op::bitAnd, 1, {en, hit});
            const auto next = addOp(g, grh::op::add, 64, {q, one64});
            const auto wr = g.createTemporaryOperation(grh::op::registerWritePort);
            g.setAttr(wr, "regSymbol", name);
            g.setAttr(wr, "writerOrder", int64_t{0});
            g.setAttr(wr, "eventEdge", std::vector<std::string>{"posedge"});
            g.addOperand(wr, fireEn);
            g.addOperand(wr, next);
            g.addOperand(wr, clk);
        }
        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        const auto groups = collectHistogramPredicateGroups(g);
        require(groups.size() == 1 && groups.front().bins.size() == 4,
                "Expected collectHistogramPredicateGroups to detect 4-bin 64b histogram bank");
        const bool changedPreserve = runPass(d, "grhsim-simplify-p8-interval",
                                             {"-unit=1", "-modular=0", "-preserve-histogram=1"});
        require(!changedPreserve && countKind(g, grh::op::ge) == 4 && countKind(g, grh::op::lt) == 4,
                "Expected -preserve-histogram=1 to leave 4-bin counter bank intact");
    }

    // 5. P8B.1: Local reduction-only assembly elimination (20-bit reduceOr + 8-bit reduceAnd + 8-bit eq 0 + 8-bit reduceXor)
    {
        Design d;
        auto& g = d.createGraph("p8_local_reduce");
        d.markAsTop("p8_local_reduce");
        std::vector<ValueId> bits;
        for (int i = 0; i < 20; ++i)
            bits.push_back(addInput(g, "b" + std::to_string(i), 1));
        const auto cat20 = addOpSpan(g, grh::op::concat, 20, bits);
        const auto redOr = addOp(g, grh::op::reduceOr, 1, {cat20});
        const auto cat8a = addOpSpan(g, grh::op::concat, 8, std::span(bits).first(8));
        const auto redAnd = addOp(g, grh::op::reduceAnd, 1, {cat8a});
        const auto cat8b = addOpSpan(g, grh::op::concat, 8, std::span(bits).subspan(8, 8));
        const auto eqZero = addOp(g, grh::op::eq, 1, {cat8b, addConst(g, 8, "8'h0")});
        std::vector<ValueId> xorBits{bits[0], bits[1], bits[0], bits[2], addConst(g, 1, "1'h1")};
        const auto catXor = addOpSpan(g, grh::op::concat, 5, xorBits);
        const auto redXor = addOp(g, grh::op::reduceXor, 1, {catXor});
        addOutput(g, "out_or", redOr);
        addOutput(g, "out_and", redAnd);
        addOutput(g, "out_eq0", eqZero);
        addOutput(g, "out_xor", redXor);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        {
            PassManager pm;
            auto addP = [&](std::string_view n, std::initializer_list<std::string_view> a = {}) {
                std::vector<std::string_view> args{"-threads=1"};
                args.insert(args.end(), a.begin(), a.end());
                std::string err;
                auto p = transform::makePass(n, args, err);
                require(static_cast<bool>(p), err);
                pm.addPass(std::move(p));
            };
            addP("grhsim-partition-cones", {"-partition-mode=event-two-layer", "-in-memory"});
            addP("grhsim-partition-coarsen", {"-in-memory"});
            addP("grhsim-partition-merge", {"-partition-mode=event-two-layer", "-in-memory"});
            addP("grhsim-partition-verify-events", {"-in-memory"});
            addP("grhsim-partition-local");
            addP("grhsim-partition-shape", {"-dispatch=gsim-byte"});
            addP("grhsim-partition-verify-plan");
            PassDiagnostics diag;
            const auto res = pm.run(d, diag);
            if (!res.success) {
                for (const auto& m : diag.messages()) std::cerr << m.context << ": " << m.message << '\n';
                throw std::runtime_error("P8B.1 local partition/verify-plan failed");
            }
        }
    }
}

void testPhase8Wave82()
{
    namespace grh = wolvrix::lib::dialect::grh;
    namespace sim = wolvrix::lib::dialect::grhsim;

    auto addReg = [](Graph& g, std::string name, int32_t w) -> OperationId {
        const auto decl = g.createOperation(grh::op::registerDecl, g.internSymbol(name));
        grh::setStateLogicalType(g, decl, {ValueType::Logic, w, false, LogicDomain::TwoState, {}});
        return decl;
    };
    auto readReg = [](Graph& g, std::string regSym, int32_t w) -> ValueId {
        const auto rd = g.createTemporaryOperation(grh::op::registerReadPort);
        g.setAttr(rd, "regSymbol", std::move(regSym));
        const auto v = g.createTemporaryValue({ValueType::Logic, w, false, LogicDomain::TwoState, {}});
        g.addResult(rd, v);
        return v;
    };
    auto addSlice = [](Graph& g, ValueId src, int64_t lo, int64_t hi) -> ValueId {
        const auto op = g.createTemporaryOperation(grh::op::sliceStatic);
        g.setAttr(op, "sliceStart", lo);
        g.setAttr(op, "sliceEnd", hi);
        const auto v = g.createTemporaryValue(
            {ValueType::Logic, static_cast<int32_t>(hi - lo + 1), false, LogicDomain::TwoState, {}});
        g.addOperand(op, src);
        g.addResult(op, v);
        return v;
    };

    // 1. P8B.4: Existing-word contiguous slice-reassembly (full + subrange + partial run + negative swap)
    {
        Design d;
        auto& g = d.createGraph("p8_slice");
        d.markAsTop("p8_slice");
        const auto x = addInput(g, "x", 32);
        const auto y = addInput(g, "y", 8);
        const auto z = addInput(g, "z", 8);

        // Full 32b contiguous reassembly -> assign(x)
        const auto s3 = addSlice(g, x, 24, 31);
        const auto s2 = addSlice(g, x, 16, 23);
        const auto s1 = addSlice(g, x, 8, 15);
        const auto s0 = addSlice(g, x, 0, 7);
        const auto fullCat = addOp(g, grh::op::concat, 32, {s3, s2, s1, s0});
        addOutput(g, "out_full", fullCat);

        // Sub-range contiguous reassembly -> sliceStatic(x, 8, 23)
        const auto m1 = addSlice(g, x, 16, 23);
        const auto m0 = addSlice(g, x, 8, 15);
        const auto subCat = addOp(g, grh::op::concat, 16, {m1, m0});
        addOutput(g, "out_sub", subCat);

        // Partial contiguous run inside mixed concat -> 4 args -> 3 args
        const auto p1 = addSlice(g, x, 16, 23);
        const auto p0 = addSlice(g, x, 8, 15);
        const auto mixCat = addOp(g, grh::op::concat, 32, {y, p1, p0, z});
        addOutput(g, "out_mix", mixCat);

        // Negative: non-contiguous byte swap must stay concat
        const auto sw0 = addSlice(g, x, 8, 15);
        const auto sw1 = addSlice(g, x, 16, 23);
        const auto swapCat = addOp(g, grh::op::concat, 16, {sw0, sw1});
        addOutput(g, "out_swap", swapCat);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        Design snap;
        auto& gBefore = snap.createGraph("p8_slice_before");
        snap.markAsTop("p8_slice_before");
        (void)gBefore;

        const bool changed = runPass(d, "grhsim-simplify-p8-slice", {"-full=1", "-partial=1"});
        require(changed, "Expected grhsim-simplify-p8-slice to rewrite contiguous concats");
        require(countKind(g, grh::op::concat) == 2,
                "Expected 4 concats -> 2 (only mixed + swap survive)");
        // Verify mixCat shrank from 4 operands to 3 operands!
        const auto mixDef = g.valueDef(mixCat);
        require(mixDef && g.opKind(mixDef) == grh::op::concat && g.opOperands(mixDef).size() == 3,
                "Expected partial contiguous run fusion to shrink mixCat 4 -> 3 operands");
        runPass(d, "grhsim-simplify-verify");
    }

    // 2. P8B.3a: Certified sparse-transition hold (H3_add + wide H3_bitOr + negative multi-writer + negative Q+1 timer)
    {
        Design d;
        auto& g = d.createGraph("p8_hold");
        d.markAsTop("p8_hold");
        const auto clk = addInput(g, "clk", 1);
        const auto rst = addInput(g, "rst", 1);
        const auto clr = addInput(g, "clr", 1);
        const auto hit = addInput(g, "hit", 1);
        const auto wEn = addInput(g, "w_en", 1);
        const auto wMask = addInput(g, "w_mask", 128);

        // (a) Single-writer H3_add: mux(rst, 0, Q + zext(hit)) with en = 1'b1
        addReg(g, "cnt_h3", 64);
        const auto q1 = readReg(g, "cnt_h3", 64);
        const auto zHit = addOp(g, grh::op::concat, 64, {addConst(g, 63, "63'h0"), hit});
        const auto sum1 = addOp(g, grh::op::add, 64, {q1, zHit});
        const auto next1 = addOp(g, grh::op::mux, 64, {rst, addConst(g, 64, "64'h0"), sum1});
        const auto one = addConst(g, 1, "1'h1");
        const auto wr1 = g.createTemporaryOperation(grh::op::registerWritePort);
        g.setAttr(wr1, "regSymbol", std::string("cnt_h3"));
        g.setAttr(wr1, "writerOrder", int64_t{1});
        g.setAttr(wr1, "eventEdge", std::vector<std::string>{"posedge"});
        g.addOperand(wr1, one);
        g.addOperand(wr1, next1);
        g.addOperand(wr1, clk);
        addOutput(g, "o_cnt", q1);

        // (b) Wide 128b single-writer H3_bitOr: mux(rst, 0, Q | mux(wEn, wMask, 0))
        addReg(g, "wide_fifo", 128);
        const auto q2 = readReg(g, "wide_fifo", 128);
        const auto gatedMask = addOp(g, grh::op::mux, 128, {wEn, wMask, addConst(g, 128, "128'h0")});
        const auto or2 = addOp(g, grh::op::bitOr, 128, {q2, gatedMask});
        const auto next2 = addOp(g, grh::op::mux, 128, {rst, addConst(g, 128, "128'h0"), or2});
        const auto wr2 = g.createTemporaryOperation(grh::op::registerWritePort);
        g.setAttr(wr2, "regSymbol", std::string("wide_fifo"));
        g.setAttr(wr2, "writerOrder", int64_t{1});
        g.setAttr(wr2, "eventEdge", std::vector<std::string>{"posedge"});
        g.addOperand(wr2, one);
        g.addOperand(wr2, next2);
        g.addOperand(wr2, clk);
        addOutput(g, "o_wide", q2);

        // (c) Negative: free-running Q + 1 timer MUST NOT be rewritten
        addReg(g, "free_timer", 64);
        const auto q3 = readReg(g, "free_timer", 64);
        const auto sum3 = addOp(g, grh::op::add, 64, {q3, addConst(g, 64, "64'h1")});
        const auto wr3 = g.createTemporaryOperation(grh::op::registerWritePort);
        g.setAttr(wr3, "regSymbol", std::string("free_timer"));
        g.setAttr(wr3, "writerOrder", int64_t{1});
        g.setAttr(wr3, "eventEdge", std::vector<std::string>{"posedge"});
        g.addOperand(wr3, one);
        g.addOperand(wr3, sum3);
        g.addOperand(wr3, clk);
        addOutput(g, "o_timer", q3);

        // (d) Negative: multi-writer keepOldValue hazard MUST NOT be rewritten
        addReg(g, "multi_reg", 64);
        const auto q4 = readReg(g, "multi_reg", 64);
        const auto wr4a = g.createTemporaryOperation(grh::op::registerWritePort);
        g.setAttr(wr4a, "regSymbol", std::string("multi_reg"));
        g.setAttr(wr4a, "writerOrder", int64_t{1});
        g.setAttr(wr4a, "eventEdge", std::vector<std::string>{"posedge"});
        g.addOperand(wr4a, clr);
        g.addOperand(wr4a, addConst(g, 64, "64'h0"));
        g.addOperand(wr4a, clk);
        const auto sum4 = addOp(g, grh::op::add, 64, {q4, addOp(g, grh::op::concat, 64, {addConst(g, 63, "63'h0"), hit})});
        const auto wr4b = g.createTemporaryOperation(grh::op::registerWritePort);
        g.setAttr(wr4b, "regSymbol", std::string("multi_reg"));
        g.setAttr(wr4b, "writerOrder", int64_t{2});
        g.setAttr(wr4b, "eventEdge", std::vector<std::string>{"posedge"});
        g.addOperand(wr4b, one);
        g.addOperand(wr4b, sum4);
        g.addOperand(wr4b, clk);
        addOutput(g, "o_multi", q4);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        const bool changed = runPass(d, "grhsim-simplify-p8-hold",
                                     {"-h1=1", "-h23=1", "-preserve-histogram=1"});
        require(changed, "Expected grhsim-simplify-p8-hold to tighten cnt_h3 and wide_fifo");

        auto findWriterEn = [&](std::string_view regName) -> std::vector<ValueId> {
            std::vector<ValueId> ens;
            for (const auto opId : g.operations()) {
                if (g.opKind(opId) != sim::op::registerWritePort) continue;
                const auto s = readAttribute<std::string>(g, opId, "regSymbol");
                if (s && *s == regName) ens.push_back(g.opOperands(opId)[1]);
            }
            return ens;
        };
        auto isConstOne = [&](ValueId v) -> bool {
            const auto def = g.valueDef(v);
            if (!def || g.opKind(def) != grh::op::constant) return false;
            const auto s = readAttribute<std::string>(g, def, "constValue");
            return s && (*s == "1'h1" || *s == "1'b1" || *s == "1'd1");
        };

        const auto e1 = findWriterEn("cnt_h3");
        const auto e2 = findWriterEn("wide_fifo");
        const auto e3 = findWriterEn("free_timer");
        const auto e4 = findWriterEn("multi_reg");
        require(e1.size() == 1 && !isConstOne(e1[0]), "cnt_h3 enable must be tightened from 1'b1");
        require(e2.size() == 1 && !isConstOne(e2[0]), "wide_fifo enable must be tightened from 1'b1");
        require(e3.size() == 1 && isConstOne(e3[0]), "free_timer Q+1 must remain always enabled");
        require(e4.size() == 2 && isConstOne(e4[1]), "multi_reg second writer must remain untouched");
        runPass(d, "grhsim-simplify-verify");
    }

    // 3. P8B.3b: Local Shannon Early-Exit on a 44-op private pure mux arm (partition + shape + verify-plan)
    {
        Design d;
        auto& g = d.createGraph("p8_shannon_exit");
        d.markAsTop("p8_shannon_exit");
        const auto cond = addInput(g, "cond", 1);
        const auto x = addInput(g, "x", 64);
        const auto fallback = addInput(g, "fallback", 64);
        ValueId cur = x;
        for (int i = 0; i < 44; ++i) {
            const auto k = addConst(g, 64, "64'h" + std::to_string(i + 3));
            cur = addOp(g, (i & 1) ? grh::op::bitXor : grh::op::add, 64, {cur, k});
        }
        const auto out = addOp(g, grh::op::mux, 64, {cond, cur, fallback});
        addOutput(g, "y", out);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        {
            PassManager pm;
            auto addP = [&](std::string_view n, std::initializer_list<std::string_view> a = {}) {
                std::vector<std::string_view> args{"-threads=1"};
                args.insert(args.end(), a.begin(), a.end());
                std::string err;
                auto p = transform::makePass(n, args, err);
                require(static_cast<bool>(p), err);
                pm.addPass(std::move(p));
            };
            addP("grhsim-partition-cones", {"-partition-mode=event-two-layer", "-in-memory"});
            addP("grhsim-partition-coarsen", {"-in-memory"});
            addP("grhsim-partition-merge", {"-partition-mode=event-two-layer", "-in-memory"});
            addP("grhsim-partition-verify-events", {"-in-memory"});
            addP("grhsim-partition-local");
            addP("grhsim-partition-shape", {"-dispatch=gsim-byte"});
            addP("grhsim-partition-verify-plan");
            PassDiagnostics diag;
            const auto res = pm.run(d, diag);
            if (!res.success) {
                for (const auto& m : diag.messages()) std::cerr << m.context << ": " << m.message << '\n';
                throw std::runtime_error("P8B.3b Shannon early-exit partition/verify-plan failed");
            }
        }
    }
}

void testPhase9Wave9()
{
    namespace grh = wolvrix::lib::dialect::grh;

    // 1. P8B.2a Wave 9: 6-input uint64_t exact truth-table Boolean resub
    {
        Design d;
        auto& g = d.createGraph("p9_resub6");
        d.markAsTop("p9_resub6");
        const auto a = addInput(g, "a", 1);
        const auto b = addInput(g, "b", 1);
        const auto c = addInput(g, "c", 1);

        // (a & b) | (a & ~b) -> a
        const auto nb = addOp(g, grh::op::bitNot, 1, {b});
        const auto ab = addOp(g, grh::op::bitAnd, 1, {a, b});
        const auto anb = addOp(g, grh::op::bitAnd, 1, {a, nb});
        const auto out1 = addOp(g, grh::op::bitOr, 1, {ab, anb});
        addOutput(g, "o1_single", out1);

        // mux(a, b, a & c) -> a & b (3+ ops -> 1 op)
        const auto ac = addOp(g, grh::op::bitAnd, 1, {a, c});
        const auto out2 = addOp(g, grh::op::mux, 1, {a, b, ac});
        addOutput(g, "o2_2lit", out2);

        // ((a & b) | ~a) | (a & ~b) -> 1'b1 (tautology)
        const auto na = addOp(g, grh::op::bitNot, 1, {a});
        const auto t1 = addOp(g, grh::op::bitOr, 1, {ab, na});
        const auto out3 = addOp(g, grh::op::bitOr, 1, {t1, anb});
        addOutput(g, "o3_const1", out3);

        // (a ^ b) ^ a -> b
        const auto axb = addOp(g, grh::op::bitXor, 1, {a, b});
        const auto out4 = addOp(g, grh::op::bitXor, 1, {axb, a});
        addOutput(g, "o4_xor", out4);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        const auto beforeOps = g.operations().size();
        const bool changed = runPass(d, "grhsim-simplify-p8-boolean",
                                     {"-implication=0", "-known-nonzero=0", "-mux-factor=0", "-resub6=1"});
        require(changed, "Expected resub6 to collapse 6-input Boolean cones");
        require(g.operations().size() < beforeOps, "Expected resub6 to strictly shrink op count");
        require(countKind(g, grh::op::mux) == 0, "Expected mux(a, b, a&c) to collapse to a&b");
        require(countKind(g, grh::op::bitXor) == 0, "Expected (a^b)^a to collapse to b");
        runPass(d, "grhsim-simplify-verify");
    }

    // 2. Wave 9 Two-Sided Disjoint Shannon Early-Exit (24-op true arm + 24-op false arm)
    {
        Design d;
        auto& g = d.createGraph("p9_shannon_twosided");
        d.markAsTop("p9_shannon_twosided");
        const auto cond = addInput(g, "cond", 1);
        const auto x = addInput(g, "x", 64);
        const auto y = addInput(g, "y", 64);
        ValueId curT = x;
        ValueId curF = y;
        for (int i = 0; i < 24; ++i) {
            const auto kt = addConst(g, 64, "64'h" + std::to_string(i + 5));
            const auto kf = addConst(g, 64, "64'h" + std::to_string(i + 17));
            curT = addOp(g, (i & 1) ? grh::op::bitXor : grh::op::add, 64, {curT, kt});
            curF = addOp(g, (i & 1) ? grh::op::add : grh::op::bitXor, 64, {curF, kf});
        }
        const auto out = addOp(g, grh::op::mux, 64, {cond, curT, curF});
        addOutput(g, "z", out);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        {
            PassManager pm;
            auto addP = [&](std::string_view n, std::initializer_list<std::string_view> a = {}) {
                std::vector<std::string_view> args{"-threads=1"};
                args.insert(args.end(), a.begin(), a.end());
                std::string err;
                auto p = transform::makePass(n, args, err);
                require(static_cast<bool>(p), err);
                pm.addPass(std::move(p));
            };
            addP("grhsim-partition-cones", {"-partition-mode=event-two-layer", "-in-memory"});
            addP("grhsim-partition-coarsen", {"-in-memory"});
            addP("grhsim-partition-merge", {"-partition-mode=event-two-layer", "-in-memory"});
            addP("grhsim-partition-verify-events", {"-in-memory"});
            addP("grhsim-partition-local");
            addP("grhsim-partition-shape", {"-dispatch=gsim-byte"});
            addP("grhsim-partition-verify-plan");
            PassDiagnostics diag;
            const auto res = pm.run(d, diag);
            if (!res.success) {
                for (const auto& m : diag.messages()) std::cerr << m.context << ": " << m.message << '\n';
                throw std::runtime_error("Wave 9 two-sided Shannon partition/verify-plan failed");
            }
        }
    }
}

void testPhase10Wave10()
{
    // 1. P10B-2: Exact bit-origin sliceCollapse (concat, lShr, invariant mux, constant mux slice)
    {
        Design d;
        auto& g = d.createGraph("p10_slice_collapse");
        d.markAsTop("p10_slice_collapse");
        const auto c = addInput(g, "c", 1);
        const auto a = addInput(g, "a", 32);
        const auto b = addInput(g, "b", 32);
        const auto common = addInput(g, "common", 16);

        // slice(concat(a, b), 47, 32) -> slice(a, 15, 0)
        const auto catAB = addOp(g, grh::op::concat, 64, {a, b});
        const auto slCat = addOp(g, grh::op::sliceStatic, 16, {catAB});
        g.setAttr(g.valueDef(slCat), "sliceStart", int64_t{32});
        g.setAttr(g.valueDef(slCat), "sliceEnd", int64_t{47});

        // slice(lShr(a, 8), 15, 0) -> slice(a, 23, 8)
        const auto sh8 = addConst(g, 32, "32'h8");
        const auto shifted = addOp(g, grh::op::lShr, 32, {a, sh8});
        const auto slShr = addOp(g, grh::op::sliceStatic, 16, {shifted});
        g.setAttr(g.valueDef(slShr), "sliceStart", int64_t{0});
        g.setAttr(g.valueDef(slShr), "sliceEnd", int64_t{15});

        // slice(mux(c, concat(a, common), concat(b, common)), 15, 0) -> common (invariant mux bypass!)
        const auto catT = addOp(g, grh::op::concat, 48, {a, common});
        const auto catF = addOp(g, grh::op::concat, 48, {b, common});
        const auto muxInv = addOp(g, grh::op::mux, 48, {c, catT, catF});
        const auto slMuxInv = addOp(g, grh::op::sliceStatic, 16, {muxInv});
        g.setAttr(g.valueDef(slMuxInv), "sliceStart", int64_t{0});
        g.setAttr(g.valueDef(slMuxInv), "sliceEnd", int64_t{15});

        // slice(mux(c, concat(a, 16'h5a5a), concat(b, 16'h5a5a)), 15, 0) -> 16'h5a5a
        const auto k5a = addConst(g, 16, "16'h5a5a");
        const auto catTK = addOp(g, grh::op::concat, 48, {a, k5a});
        const auto catFK = addOp(g, grh::op::concat, 48, {b, k5a});
        const auto muxK = addOp(g, grh::op::mux, 48, {c, catTK, catFK});
        const auto slMuxK = addOp(g, grh::op::sliceStatic, 16, {muxK});
        g.setAttr(g.valueDef(slMuxK), "sliceStart", int64_t{0});
        g.setAttr(g.valueDef(slMuxK), "sliceEnd", int64_t{15});

        addOutput(g, "z_cat", slCat);
        addOutput(g, "z_shr", slShr);
        addOutput(g, "z_inv", slMuxInv);
        addOutput(g, "z_const", slMuxK);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        auto before = d.clone();
        const bool changed = runPass(d, "grhsim-simplify-p8-slice", {"-full=0", "-partial=0", "-slice-collapse=1"});
        require(changed, "Expected P10 sliceCollapse to simplify concat/lShr/mux slices");
        require(countKind(g, grh::op::concat) == 0, "Expected dead concats eliminated after sliceCollapse");
        require(countKind(g, grh::op::lShr) == 0, "Expected dead lShr eliminated after sliceCollapse");
        require(countKind(g, grh::op::mux) == 0, "Expected invariant muxes eliminated after sliceCollapse");
        const auto diff = simplify::verifyDifferentialEquivalence(*before.findGraph("p10_slice_collapse"), g, 256);
        require(diff.proven(), "Differential equivalence failed for P10 sliceCollapse: " + diff.reason);
        runPass(d, "grhsim-simplify-verify");
    }

    // 2. P10B-2 / P12B-1: firrtl.when-preserving nestedMux + bitMask + resub6
    {
        Design d;
        auto& g = d.createGraph("p10_bool_when_mask");
        d.markAsTop("p10_bool_when_mask");
        const auto c1 = addInput(g, "c1", 1);
        const auto c2 = addInput(g, "c2", 1);
        const auto c3 = addInput(g, "c3", 1);
        const auto x = addInput(g, "x", 8);
        const auto y = addInput(g, "y", 8);

        // Non-when mux(c1, x, mux(c2, x, y)) -> mux(c1 | c2, x, y)
        const auto mInner1 = addOp(g, grh::op::mux, 8, {c2, x, y});
        const auto mOuter1 = addOp(g, grh::op::mux, 8, {c1, x, mInner1});

        // Non-when mux(c1, mux(c2, x, y), y) -> mux(c1 & c2, x, y)
        const auto mInner2 = addOp(g, grh::op::mux, 8, {c2, x, y});
        const auto mOuter2 = addOp(g, grh::op::mux, 8, {c1, mInner2, y});

        // firrtl.when-tagged mux MUST be preserved untouched (protects partition/guide semantic anchors!)
        const auto mWhenInner = addOp(g, grh::op::mux, 8, {c2, x, y});
        const auto mWhenOuter = addOp(g, grh::op::mux, 8, {c1, x, mWhenInner});
        g.setAttr(g.valueDef(mWhenOuter), "firrtl.when", true);

        // Single-bit masks: eq(x & 8'h10, 8'h10), eq(x & 8'h10, 8'h0), reduceOr(x & 8'h04)
        const auto m10 = addConst(g, 8, "8'h10");
        const auto m04 = addConst(g, 8, "8'h04");
        const auto z8 = addConst(g, 8, "8'h0");
        const auto xm10 = addOp(g, grh::op::bitAnd, 8, {x, m10});
        const auto eqBit4 = addOp(g, grh::op::eq, 1, {xm10, m10});
        const auto eqBit4Zero = addOp(g, grh::op::eq, 1, {xm10, z8});
        const auto xm04 = addOp(g, grh::op::bitAnd, 8, {x, m04});
        const auto redBit2 = addOp(g, grh::op::reduceOr, 1, {xm04});

        // Non-when 1-bit mux(c1, c2, c1 & c3) -> resub6 collapses to c1 & c2
        const auto c1c3 = addOp(g, grh::op::bitAnd, 1, {c1, c3});
        const auto mBool = addOp(g, grh::op::mux, 1, {c1, c2, c1c3});

        addOutput(g, "z_m1", mOuter1);
        addOutput(g, "z_m2", mOuter2);
        addOutput(g, "z_mw", mWhenOuter);
        addOutput(g, "z_b4", eqBit4);
        addOutput(g, "z_b4z", eqBit4Zero);
        addOutput(g, "z_b2", redBit2);
        addOutput(g, "z_mb", mBool);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        auto before = d.clone();
        const bool changed = runPass(d, "grhsim-simplify-p8-boolean",
                                     {"-implication=0", "-known-nonzero=0", "-mux-factor=0",
                                      "-nested-mux=1", "-bit-mask=1", "-resub6=1"});
        require(changed, "Expected P12B boolean pass to simplify non-when nested muxes, bit masks, and resub6");
        require(countKind(g, grh::op::mux) == 4, "Expected 7 muxes -> 4 muxes (2 collapsed + 2 firrtl.when preserved)");
        require(countKind(g, grh::op::eq) == 0, "Expected single-bit mask eqs collapsed to sliceStatic");
        require(countKind(g, grh::op::reduceOr) == 0, "Expected single-bit mask reduceOr collapsed to sliceStatic");
        const auto diff = simplify::verifyDifferentialEquivalence(*before.findGraph("p10_bool_when_mask"), g, 256);
        require(diff.proven(), "Differential equivalence failed for P12B bool/when/mask: " + diff.reason);
        runPass(d, "grhsim-simplify-verify");
    }

    // 3. P10B-1: Shannon Early-Exit through inner LocalSelect zero-masked muxes + 2-bit assembly reduction
    {
        Design d;
        auto& g = d.createGraph("p10_shannon_inner_select");
        d.markAsTop("p10_shannon_inner_select");
        const auto en = addInput(g, "en", 1);
        const auto s = addInput(g, "s", 1);
        const auto x = addInput(g, "x", 64);
        const auto z64 = addConst(g, 64, "64'h0");
        ValueId cur = x;
        for (int i = 0; i < 42; ++i) {
            const auto k = addConst(g, 64, "64'h" + std::to_string(i + 3));
            const auto step = addOp(g, (i & 1) ? grh::op::bitXor : grh::op::add, 64, {cur, k});
            // Interleave inner zero-masked muxes (which planSelect marks LocalSelect::MaskTrue!)
            cur = (i % 7 == 3) ? addOp(g, grh::op::mux, 64, {s, step, z64}) : step;
        }
        const auto out = addOp(g, grh::op::mux, 64, {en, cur, z64});
        const auto cat2 = addOp(g, grh::op::concat, 2, {en, s});
        const auto red2 = addOp(g, grh::op::reduceOr, 1, {cat2});
        addOutput(g, "z", out);
        addOutput(g, "r", red2);

        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        {
            PassManager pm;
            auto addP = [&](std::string_view n, std::initializer_list<std::string_view> a = {}) {
                std::vector<std::string_view> args{"-threads=1"};
                args.insert(args.end(), a.begin(), a.end());
                std::string err;
                auto p = transform::makePass(n, args, err);
                require(static_cast<bool>(p), err);
                pm.addPass(std::move(p));
            };
            addP("grhsim-partition-cones", {"-partition-mode=event-two-layer", "-in-memory"});
            addP("grhsim-partition-coarsen", {"-in-memory"});
            addP("grhsim-partition-merge", {"-partition-mode=event-two-layer", "-in-memory"});
            addP("grhsim-partition-verify-events", {"-in-memory"});
            addP("grhsim-partition-local");
            addP("grhsim-partition-shape", {"-dispatch=gsim-byte"});
            addP("grhsim-partition-verify-plan");
            PassDiagnostics diag;
            const auto res = pm.run(d, diag);
            if (!res.success) {
                for (const auto& m : diag.messages()) std::cerr << m.context << ": " << m.message << '\n';
                throw std::runtime_error("Wave 10 Shannon inner-select + 2-bit reduce partition/verify-plan failed");
            }
        }
    }
}

} // namespace

int main()
{
    try {
        testCanonicalAndDifferential();
        testEventFireTreeProtection();
        testFourStateAndSignedNegativeSafety();
        testWave44CanonicalAndPriorityBalance();
        testNestedSelfHoldExtraction();
        testPhase8Wave81();
        testPhase8Wave82();
        testPhase9Wave9();
        testPhase10Wave10();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
