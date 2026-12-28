#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/grhsim-simplify/equivalence.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/pass_factory.hpp"

#include <cstdint>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace simplify = wolvrix::lib::transform::simplify;
namespace transform = wolvrix::lib::transform;

void require(bool condition, std::string_view message)
{
    if (!condition) throw std::runtime_error(std::string(message));
}

bool runPass(Design& design, std::string_view name, std::initializer_list<std::string_view> extra = {})
{
    std::vector<std::string_view> args{"-threads=4"};
    args.insert(args.end(), extra.begin(), extra.end());
    std::string error;
    auto pass = transform::makePass(name, args, error);
    require(static_cast<bool>(pass), error);
    PassManager manager;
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

ValueId addIn(Graph& g, std::string_view name, int32_t width)
{
    const auto v = g.createValue(g.internSymbol(name), {ValueType::Logic, width, false, LogicDomain::TwoState, {}});
    g.bindInputPort(name, v);
    return v;
}

ValueId addConst(Graph& g, int32_t width, uint64_t val)
{
    const auto op = g.createTemporaryOperation(grh::op::constant);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
    g.addResult(op, v);
    std::ostringstream os;
    os << width << "'h" << std::hex << val;
    g.setAttr(op, "constValue", os.str());
    return v;
}

ValueId addWideConstHex(Graph& g, int32_t width, std::string_view hex)
{
    const auto op = g.createTemporaryOperation(grh::op::constant);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
    g.addResult(op, v);
    g.setAttr(op, "constValue", std::to_string(width) + "'h" + std::string(hex));
    return v;
}

ValueId addOp(Graph& g, OperationKind kind, int32_t width, std::initializer_list<ValueId> args)
{
    const auto op = g.createTemporaryOperation(kind);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
    for (const auto a : args) g.addOperand(op, a);
    g.addResult(op, v);
    return v;
}

ValueId addOpVec(Graph& g, OperationKind kind, int32_t width, const std::vector<ValueId>& args)
{
    const auto op = g.createTemporaryOperation(kind);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
    for (const auto a : args) g.addOperand(op, a);
    g.addResult(op, v);
    return v;
}

ValueId addSlice(Graph& g, ValueId src, int64_t hi, int64_t lo)
{
    const auto op = g.createTemporaryOperation(grh::op::sliceStatic);
    const auto v = g.createTemporaryValue(
        {ValueType::Logic, static_cast<int32_t>(hi - lo + 1), false, LogicDomain::TwoState, {}});
    g.addOperand(op, src);
    g.addResult(op, v);
    g.setAttr(op, "sliceStart", lo);
    g.setAttr(op, "sliceEnd", hi);
    return v;
}

std::size_t countKind(const Graph& g, OperationKind kind)
{
    std::size_t n = 0;
    for (const auto op : g.operations())
        if (g.opKind(op) == kind) ++n;
    return n;
}

void buildWordMatchTestDesign(Design& d, bool includeWideOr)
{
    auto& g = d.createGraph("wm_dut");
    d.markAsTop("wm_dut");

    const auto inst = addIn(g, "inst", 32);
    const auto valid = addIn(g, "valid", 1);
    const auto x8 = addIn(g, "x8", 8);

    // 1. Conjunction lifting: valid & (inst[6:0]==0x57) & (inst[14:12]==3'b010) & !inst[25] & inst[31]
    const auto opEq = addOp(g, grh::op::eq, 1, {addSlice(g, inst, 6, 0), addConst(g, 7, 0x57)});
    const auto f3Eq = addOp(g, grh::op::eq, 1, {addSlice(g, inst, 14, 12), addConst(g, 3, 2)});
    const auto notB25 = addOp(g, grh::op::bitNot, 1, {addSlice(g, inst, 25, 25)});
    const auto b31 = addSlice(g, inst, 31, 31);
    const auto c1 = addOp(g, grh::op::bitAnd, 1, {valid, opEq});
    const auto c2 = addOp(g, grh::op::bitAnd, 1, {c1, f3Eq});
    const auto c3 = addOp(g, grh::op::bitAnd, 1, {c2, notB25});
    const auto c4 = addOp(g, grh::op::bitAnd, 1, {c3, b31});
    g.bindOutputPort("out_and_lift", c4);

    // 2. Contradiction: (inst[6:0]==0x57) & (inst[6:0]==0x33) -> 1'b0
    const auto opEq33 = addOp(g, grh::op::eq, 1, {addSlice(g, inst, 6, 0), addConst(g, 7, 0x33)});
    const auto contra = addOp(g, grh::op::bitAnd, 1, {opEq, opEq33});
    g.bindOutputPort("out_contra", contra);

    // 3. De Morgan negated OR: ((inst & 0x7f) != 0x57) | ((inst & 0x7000) != 0x2000)
    const auto ne1 = addOp(g, grh::op::ne, 1, {addOp(g, grh::op::bitAnd, 32, {inst, addConst(g, 32, 0x7f)}),
                                               addConst(g, 32, 0x57)});
    const auto ne2 = addOp(g, grh::op::ne, 1, {addOp(g, grh::op::bitAnd, 32, {inst, addConst(g, 32, 0x7000)}),
                                               addConst(g, 32, 0x2000)});
    const auto demorg = addOp(g, grh::op::bitOr, 1, {ne1, ne2});
    g.bindOutputPort("out_demorgan", demorg);

    // 4. Exact SOP 4-cube Quine-McCluskey collapse:
    //    (inst & 0x707f) == {0x0057, 0x1057, 0x2057, 0x3057} -> (inst & 0x407f) == 0x0057!
    auto makeCube = [&](uint64_t mask, uint64_t pat) {
        return addOp(g, grh::op::eq, 1,
                     {addOp(g, grh::op::bitAnd, 32, {inst, addConst(g, 32, mask)}), addConst(g, 32, pat)});
    };
    const auto q0 = makeCube(0x707f, 0x0057);
    const auto q1 = makeCube(0x707f, 0x1057);
    const auto q2 = makeCube(0x707f, 0x2057);
    const auto q3 = makeCube(0x707f, 0x3057);
    const auto qm = addOp(g, grh::op::bitOr, 1,
                          {addOp(g, grh::op::bitOr, 1, {q0, q1}), addOp(g, grh::op::bitOr, 1, {q2, q3})});
    g.bindOutputPort("out_qm4", qm);

    // 5. Subsumption + consensus drop: ((inst & 0x7f) == 0x57) | ((inst & 0x707f) == 0x1057) | ((inst & 0x707f) == 0x1017)
    const auto sub0 = makeCube(0x7f, 0x57);
    const auto sub1 = makeCube(0x707f, 0x1057); // subsumed by sub0
    const auto sub2 = makeCube(0x707f, 0x1017); // differs from sub0 on bit 6 -> consensus drops bit 6!
    const auto subOr = addOp(g, grh::op::bitOr, 1, {addOp(g, grh::op::bitOr, 1, {sub0, sub1}), sub2});
    g.bindOutputPort("out_sub_cons", subOr);

    // 6. Tautology: ((x8 & 1) == 0) | ((x8 & 1) == 1) -> 1'b1
    const auto t0 = addOp(g, grh::op::eq, 1, {addOp(g, grh::op::bitAnd, 8, {x8, addConst(g, 8, 1)}), addConst(g, 8, 0)});
    const auto t1 = addOp(g, grh::op::eq, 1, {addOp(g, grh::op::bitAnd, 8, {x8, addConst(g, 8, 1)}), addConst(g, 8, 1)});
    g.bindOutputPort("out_taut", addOp(g, grh::op::bitOr, 1, {t0, t1}));

    // 7. Single-word concat == const: {inst[31:25], inst[14:12], ~inst[11], inst[6:0]} == 18'h2a557
    const auto catWord = addOp(g, grh::op::concat, 18,
                               {addSlice(g, inst, 31, 25),
                                addSlice(g, inst, 14, 12),
                                addOp(g, grh::op::bitNot, 1, {addSlice(g, inst, 11, 11)}),
                                addSlice(g, inst, 6, 0)});
    const auto catWordEq = addOp(g, grh::op::eq, 1, {catWord, addConst(g, 18, 0x2a557)});
    g.bindOutputPort("out_concat_word", catWordEq);

    // 8. 12-bit concat of 1-bit slices == 12'hfff -> single word match (inst & 0xfff) == 0xfff!
    std::vector<ValueId> allOneBits;
    for (int i = 0; i < 12; ++i)
        allOneBits.push_back(addSlice(g, inst, i, i));
    const auto cat12 = addOpVec(g, grh::op::concat, 12, allOneBits);
    const auto eq12 = addOp(g, grh::op::eq, 1, {cat12, addConst(g, 12, 0xfff)});
    g.bindOutputPort("out_cat_allones", eq12);

    if (includeWideOr) {
        // 9. Wide 128-bit concat of 1-bit signals != 0 (like compute_node_61728 / 73067!) -> balanced bitOr tree!
        std::vector<ValueId> wideBits;
        wideBits.reserve(128);
        for (int i = 0; i < 128; ++i) {
            const auto bi = addSlice(g, inst, i % 32, i % 32);
            const auto xbi = addSlice(g, x8, i % 8, i % 8);
            wideBits.push_back(addOp(g, grh::op::bitAnd, 1, {bi, xbi}));
        }
        const auto wideCat = addOpVec(g, grh::op::concat, 128, wideBits);
        const auto wideNe0 = addOp(g, grh::op::ne, 1, {wideCat, addWideConstHex(g, 128, "0")});
        g.bindOutputPort("out_wide_ne0", wideNe0);
    }
}

void testWordMatchRewrites()
{
    // Part A: Pure word-match + SOP minimization + concat-on-single-word MUST strictly shrink ops!
    {
        Design ref, opt;
        buildWordMatchTestDesign(ref, false);
        buildWordMatchTestDesign(opt, false);
        runPass(ref, "grhsim-simplify-import");
        runPass(ref, "grhsim-simplify-normalize");
        runPass(opt, "grhsim-simplify-import");
        runPass(opt, "grhsim-simplify-normalize");

        auto* optG = opt.findGraph("wm_dut");
        const auto opsBefore = optG->operations().size();
        const auto concatsBefore = countKind(*optG, grh::op::concat);
        require(concatsBefore == 2, "Expected 2 concats before wordmatch");

        const bool changed = runPass(opt, "grhsim-simplify-wordmatch", {"-mode=region"});
        require(changed, "grhsim-simplify-wordmatch -mode=region must report changed=true");
        runPass(opt, "grhsim-simplify-share");
        runPass(opt, "grhsim-simplify-fold");
        runPass(opt, "grhsim-simplify-verify");

        const auto opsAfter = optG->operations().size();
        const auto concatsAfter = countKind(*optG, grh::op::concat);
        require(concatsAfter == 0, "Expected 0 concats after wordmatch");
        require(opsAfter < opsBefore,
                "Expected strict op reduction: before=" + std::to_string(opsBefore) + " after=" + std::to_string(opsAfter));

        const auto proof = simplify::verifyDifferentialEquivalence(*ref.findGraph("wm_dut"), *optG, 1024, 0xCAFEBABE12345678ULL);
        require(proof.proven(), "Differential equivalence (Part A) failed: " + proof.reason);
        std::cout << "[PASS] Part A (WordMatch + SOP): ops " << opsBefore << " -> " << opsAfter
                  << ", concats " << concatsBefore << " -> 0, 1024-vec BV diff PROVEN\n";
    }

    // Part B: Wide 128-bit concat != 0 elimination + full combined graph 1024-vector equivalence!
    {
        Design ref, opt;
        buildWordMatchTestDesign(ref, true);
        buildWordMatchTestDesign(opt, true);
        runPass(ref, "grhsim-simplify-import");
        runPass(ref, "grhsim-simplify-normalize");
        runPass(opt, "grhsim-simplify-import");
        runPass(opt, "grhsim-simplify-normalize");

        auto* optG = opt.findGraph("wm_dut");
        require(countKind(*optG, grh::op::concat) == 3, "Expected 3 concats before wordmatch (Part B)");
        require(runPass(opt, "grhsim-simplify-wordmatch", {"-mode=region", "-concat-reduce=1"}),
                "wordmatch -mode=region -concat-reduce=1 should report changed=true (Part B)");
        runPass(opt, "grhsim-simplify-verify");
        require(countKind(*optG, grh::op::concat) == 0, "Expected 0 concats after wordmatch (Part B)");

        const auto proof = simplify::verifyDifferentialEquivalence(*ref.findGraph("wm_dut"), *optG, 1024, 0xFEEDFACE87654321ULL);
        require(proof.proven(), "Differential equivalence (Part B) failed: " + proof.reason);
        std::cout << "[PASS] Part B (Wide 128b concat != 0, -concat-reduce=1): concats 3 -> 0, 1024-vec BV diff PROVEN\n";
    }
}

void testSmallBitConcatPrefixSharing()
{
    auto build = [](Design& d) {
        auto& g = d.createGraph("p286_dut");
        d.markAsTop("p286_dut");
        const auto a = addIn(g, "a", 1);
        const auto b = addIn(g, "b", 1);
        const auto c = addIn(g, "c", 1);
        const auto dBit = addIn(g, "d", 1);
        const auto e = addIn(g, "e", 1);
        const auto f = addIn(g, "f", 1);
        const auto gBit = addIn(g, "g", 1);
        const auto h = addIn(g, "h", 1);

        // Exact #2 CP Task 286 pattern: 3 overlapping 5-bit `concat == 5'h1f` sharing (d, e) and (b, c, d, e)!
        const auto c1 = addOpVec(g, grh::op::concat, 5, {e, dBit, c, b, a});
        const auto c2 = addOpVec(g, grh::op::concat, 5, {e, dBit, h, gBit, f});
        const auto c3 = addOpVec(g, grh::op::concat, 5, {e, dBit, c, b, f});
        const auto c4 = addOpVec(g, grh::op::concat, 4, {a, b, f, h});
        g.bindOutputPort("o1", addOp(g, grh::op::eq, 1, {c1, addConst(g, 5, 0x1f)}));
        g.bindOutputPort("o2", addOp(g, grh::op::eq, 1, {c2, addConst(g, 5, 0x1f)}));
        g.bindOutputPort("o3", addOp(g, grh::op::eq, 1, {c3, addConst(g, 5, 0x1f)}));
        g.bindOutputPort("o4", addOp(g, grh::op::ne, 1, {c4, addConst(g, 4, 0x0)}));
    };

    Design ref, opt;
    build(ref);
    build(opt);
    runPass(ref, "grhsim-simplify-import");
    runPass(ref, "grhsim-simplify-normalize");
    runPass(opt, "grhsim-simplify-import");
    runPass(opt, "grhsim-simplify-normalize");

    auto* optG = opt.findGraph("p286_dut");
    require(countKind(*optG, grh::op::concat) == 4, "Expected 4 small concats before wordmatch");
    require(runPass(opt, "grhsim-simplify-wordmatch", {"-mode=legacy"}),
            "Expected legacy wordmatch changed=true on small concats");
    runPass(opt, "grhsim-simplify-share");
    runPass(opt, "grhsim-simplify-fold");
    runPass(opt, "grhsim-simplify-verify");
    require(countKind(*optG, grh::op::concat) == 0, "Expected 0 concats after legacy small-bit concat lowering");

    // Exhaustive 2^8 = 256 truth-table proof!
    const auto proof = simplify::verifyDifferentialEquivalence(*ref.findGraph("p286_dut"), *optG, 256, 0x1234ULL, 12);
    require(proof.proven(), "Small-bit concat prefix sharing equivalence failed: " + proof.reason);
    std::cout << "[PASS] testSmallBitConcatPrefixSharing (legacy mode): 4 -> 0 concats, exhaustive 2^8 BV diff PROVEN\n";
}

void testRegionScopedWordMatchAndShareHygiene()
{
    auto build = [](Design& d) {
        auto& g = d.createGraph("region_dut");
        d.markAsTop("region_dut");
        const auto inst = addIn(g, "inst", 32);
        const auto enA = addIn(g, "enA", 1);
        const auto enB = addIn(g, "enB", 1);
        const auto a = addIn(g, "a", 1);
        const auto b = addIn(g, "b", 1);
        const auto c = addIn(g, "c", 1);
        const auto dBit = addIn(g, "d", 1);
        const auto e = addIn(g, "e", 1);

        // Two completely separate output cones computing the SAME lifted word-match predicate:
        //   (inst[6:0] == 0x57) & (inst[14:12] == 2) & inst[31]
        // In default region mode, each cone gets its own private region-tagged ops, and
        // `grhsim-simplify-share` MUST keep them unshared across cones!
        auto makeConePred = [&](ValueId en) {
            const auto p1 = addOp(g, grh::op::eq, 1, {addSlice(g, inst, 6, 0), addConst(g, 7, 0x57)});
            const auto p2 = addOp(g, grh::op::eq, 1, {addSlice(g, inst, 14, 12), addConst(g, 3, 2)});
            const auto p3 = addSlice(g, inst, 31, 31);
            const auto m1 = addOp(g, grh::op::bitAnd, 1, {p1, p2});
            const auto m2 = addOp(g, grh::op::bitAnd, 1, {m1, p3});
            return addOp(g, grh::op::bitAnd, 1, {en, m2});
        };
        g.bindOutputPort("cone_a", makeConePred(enA));
        g.bindOutputPort("cone_b", makeConePred(enB));

        // Same-cone duplicate: two identical lifted predicates feeding ONE output cone MUST share!
        const auto s1 = makeConePred(a);
        const auto s2 = makeConePred(b);
        g.bindOutputPort("cone_same", addOp(g, grh::op::bitOr, 1, {s1, s2}));

        // Small 5-bit concat == 5'h1f MUST NOT be expanded in default region mode (concatReduce=0).
        const auto smallCat = addOpVec(g, grh::op::concat, 5, {e, dBit, c, b, a});
        g.bindOutputPort("small_cat", addOp(g, grh::op::eq, 1, {smallCat, addConst(g, 5, 0x1f)}));
    };

    Design ref, optRegion, optOff;
    build(ref);
    build(optRegion);
    build(optOff);

    for (auto* d : {&ref, &optRegion, &optOff}) {
        runPass(*d, "grhsim-simplify-import");
        runPass(*d, "grhsim-simplify-normalize");
    }

    // 1. Default (no args) and -mode=off must both be strict no-ops in Phase 2.
    const auto opsOffBefore = optOff.findGraph("region_dut")->operations().size();
    require(!runPass(optOff, "grhsim-simplify-wordmatch"),
            "default wordmatch (Phase 2 off) must return changed=false");
    require(!runPass(optOff, "grhsim-simplify-wordmatch", {"-mode=off"}),
            "-mode=off must return changed=false");
    require(optOff.findGraph("region_dut")->operations().size() == opsOffBefore,
            "-mode=off must not modify operation count");

    // 2. Explicit region mode + share + fold + verify:
    auto* gReg = optRegion.findGraph("region_dut");
    require(runPass(optRegion, "grhsim-simplify-wordmatch", {"-mode=region"}),
            "region wordmatch must lift cones");
    runPass(optRegion, "grhsim-simplify-share");
    runPass(optRegion, "grhsim-simplify-fold");
    runPass(optRegion, "grhsim-simplify-verify");

    // Small 5-bit concat must remain intact (concatReduce=0 default).
    require(countKind(*gReg, grh::op::concat) == 1,
            "Default region mode must not expand small 5-bit concat, got " +
            std::to_string(countKind(*gReg, grh::op::concat)));

    // 3 distinct cones (cone_a, cone_b, cone_same) must have 3 separate masked eqs
    // (NOT merged into 1 across cones by wordmatch OR shareGraph!), while the two copies
    // inside cone_same MUST have merged into 1!
    std::size_t masked32Eqs = 0;
    for (const auto op : gReg->operations()) {
        if (gReg->opKind(op) == grh::op::eq) {
            const auto args = gReg->opOperands(op);
            if (args.size() == 2 && gReg->valueWidth(args[0]) == 32) ++masked32Eqs;
        }
    }
    require(masked32Eqs == 3,
            "Expected exactly 3 region-isolated 32b masked eqs (1 per cone; same-cone shared, cross-cone unshared), got " +
            std::to_string(masked32Eqs));

    const auto proof = simplify::verifyDifferentialEquivalence(*ref.findGraph("region_dut"), *gReg, 1024, 0x5050ABCD1234ULL);
    require(proof.proven(), "Region-scoped wordmatch + share equivalence failed: " + proof.reason);
    std::cout << "[PASS] testRegionScopedWordMatchAndShareHygiene: 3 region-isolated eqs, small concat intact, -mode=off no-op, 1024-vec BV diff PROVEN\n";
}

void testDecodePriorityOpportunityPreservation()
{
    auto build = [](Design& d) {
        auto& g = d.createGraph("prio_opp_dut");
        d.markAsTop("prio_opp_dut");
        const auto sel = addIn(g, "sel", 4);

        // 9-row decode family on `sel` (>= partition::minDecodeRows == 8): rows 0..8.
        std::vector<ValueId> rows;
        for (uint64_t k = 0; k < 9; ++k)
            rows.push_back(addOp(g, grh::op::eq, 1, {sel, addConst(g, 4, k)}));
        for (uint64_t k = 4; k < 8; ++k)
            g.bindOutputPort("out_row_" + std::to_string(k), rows[k]);

        // 1. Priority-masked row: `rows[8] & ~(rows[0] | rows[1] | rows[2] | rows[3])`.
        //    `orCubeMin` MUST protect this single-family OR-tree so `priority.cpp`
        //    eliminates the ENTIRE mask tree + bitNot + bitAnd to just `rows[8]`!
        const auto pMask = addOp(g, grh::op::bitOr, 1, {
            addOp(g, grh::op::bitOr, 1, {rows[0], rows[1]}),
            addOp(g, grh::op::bitOr, 1, {rows[2], rows[3]}),
        });
        const auto prioGated = addOp(g, grh::op::bitAnd, 1, {rows[8], addOp(g, grh::op::bitNot, 1, {pMask})});
        g.bindOutputPort("out_prio_row8", prioGated);

        // 2. Non-priority 4-cube OR on a separate word `inst`: MUST STILL be minimized by `orCubeMin`!
        const auto inst = addIn(g, "inst", 16);
        auto makeCube = [&](uint64_t mask, uint64_t pat) {
            return addOp(g, grh::op::eq, 1,
                         {addOp(g, grh::op::bitAnd, 16, {inst, addConst(g, 16, mask)}), addConst(g, 16, pat)});
        };
        const auto q01 = addOp(g, grh::op::bitOr, 1, {makeCube(0x3f, 0x05), makeCube(0x3f, 0x15)});
        const auto q23 = addOp(g, grh::op::bitOr, 1, {makeCube(0x3f, 0x25), makeCube(0x3f, 0x35)});
        g.bindOutputPort("out_nonprio_qm4", addOp(g, grh::op::bitOr, 1, {q01, q23}));
    };

    Design ref, opt;
    build(ref);
    build(opt);
    runPass(ref, "grhsim-simplify-import");
    runPass(ref, "grhsim-simplify-normalize");

    runPass(opt, "grhsim-simplify-import");
    runPass(opt, "grhsim-simplify-normalize");
    runPass(opt, "grhsim-simplify-wordmatch", {"-mode=region"});
    runPass(opt, "grhsim-simplify-share");
    runPass(opt, "grhsim-simplify-fold");
    runPass(opt, "grhsim-partition-decode");
    runPass(opt, "grhsim-simplify-priority");
    runPass(opt, "grhsim-simplify-verify");

    const auto* gOpt = opt.findGraph("prio_opp_dut");
    // Priority mask OR-tree + bitNot + bitAnd must ALL be eliminated (0 bitOr, 0 bitNot, 0 1-bit bitAnd)!
    require(countKind(*gOpt, grh::op::bitOr) == 0,
            "Expected 0 bitOr after opportunity-safe wordmatch + priority, got " +
            std::to_string(countKind(*gOpt, grh::op::bitOr)));
    require(countKind(*gOpt, grh::op::bitNot) == 0,
            "Expected 0 bitNot after opportunity-safe wordmatch + priority, got " +
            std::to_string(countKind(*gOpt, grh::op::bitNot)));

    const auto proof = simplify::verifyDifferentialEquivalence(*ref.findGraph("prio_opp_dut"), *gOpt, 1024, 0xABCD98765432ULL);
    require(proof.proven(), "Opportunity-safe wordmatch + priority equivalence failed: " + proof.reason);
    std::cout << "[PASS] testDecodePriorityOpportunityPreservation: 0 bitOr, 0 bitNot, 1024-vec BV diff PROVEN\n";
}

void testBoundarySafeWordMatch()
{
    auto build = [](Design& d) {
        auto& g = d.createGraph("safe_wm_dut");
        d.markAsTop("safe_wm_dut");
        const auto w1 = addIn(g, "w1", 32);
        const auto w2 = addIn(g, "w2", 32);

        // 1. Private single-use slices on w1: MUST be lifted under -mode=safe!
        const auto p1 = addOp(g, grh::op::eq, 1, {addSlice(g, w1, 6, 0), addConst(g, 7, 0x57)});
        const auto p2 = addOp(g, grh::op::eq, 1, {addSlice(g, w1, 14, 12), addConst(g, 3, 2)});
        g.bindOutputPort("o_private", addOp(g, grh::op::bitAnd, 1, {p1, p2}));

        // 2. Shared multi-use slice on w2: MUST NOT be lifted under -mode=safe!
        const auto sharedSlice = addSlice(g, w2, 6, 0);
        g.bindOutputPort("o_shared_raw", sharedSlice);
        const auto q1 = addOp(g, grh::op::eq, 1, {sharedSlice, addConst(g, 7, 0x33)});
        const auto q2 = addOp(g, grh::op::eq, 1, {addSlice(g, w2, 14, 12), addConst(g, 3, 5)});
        g.bindOutputPort("o_shared_and", addOp(g, grh::op::bitAnd, 1, {q1, q2}));
    };

    Design ref, opt;
    build(ref);
    build(opt);
    runPass(ref, "grhsim-simplify-import");
    runPass(ref, "grhsim-simplify-normalize");

    runPass(opt, "grhsim-simplify-import");
    runPass(opt, "grhsim-simplify-normalize");
    require(runPass(opt, "grhsim-simplify-wordmatch", {"-mode=safe"}),
            "-mode=safe must lift the private single-use slice conjunction");
    runPass(opt, "grhsim-simplify-verify");

    const auto* gOpt = opt.findGraph("safe_wm_dut");
    std::size_t lifted32Eqs = 0;
    for (const auto opId : gOpt->operations()) {
        if (gOpt->opKind(opId) == grh::op::eq) {
            const auto args = gOpt->opOperands(opId);
            if (args.size() == 2 && gOpt->valueWidth(args[0]) == 32) ++lifted32Eqs;
        }
    }
    require(lifted32Eqs == 1,
            "Expected exactly 1 lifted 32-bit eq (private w1 lifted, shared w2 rejected), got " +
            std::to_string(lifted32Eqs));

    const auto proof = simplify::verifyDifferentialEquivalence(*ref.findGraph("safe_wm_dut"), *gOpt, 1024, 0x5AFE00001234ULL);
    require(proof.proven(), "Boundary-safe wordmatch equivalence failed: " + proof.reason);
    std::cout << "[PASS] testBoundarySafeWordMatch: 1 private lift, 0 shared lifts, 1024-vec BV diff PROVEN\n";
}

} // namespace

int main()
{
    try {
        testWordMatchRewrites();
        testSmallBitConcatPrefixSharing();
        testRegionScopedWordMatchAndShareHygiene();
        testDecodePriorityOpportunityPreservation();
        testBoundarySafeWordMatch();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
