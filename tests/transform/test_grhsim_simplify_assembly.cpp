#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/equivalence.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace transform = wolvrix::lib::transform;
namespace simplify = transform::simplify;

void require(bool condition, std::string_view message)
{
    if (!condition) throw std::runtime_error(std::string(message));
}

bool runPass(Design& design, std::string_view name, std::initializer_list<std::string_view> extra = {})
{
    std::vector<std::string_view> args;
    if (name != "grh.verify") args.push_back("-threads=4");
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

ValueId addInput(Graph& g, std::string_view name, int32_t width, bool isSigned = false)
{
    const auto v = g.createValue(g.internSymbol(name), {ValueType::Logic, width, isSigned, LogicDomain::TwoState, {}});
    g.bindInputPort(name, v);
    return v;
}

ValueId addConst(Graph& g, int32_t width, std::string_view lit, bool isSigned = false)
{
    const auto op = g.createTemporaryOperation(grh::op::constant);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, isSigned, LogicDomain::TwoState, {}});
    g.addResult(op, v);
    g.setAttr(op, "constValue", std::string(lit));
    return v;
}

ValueId addOp(Graph& g, OperationKind kind, int32_t width, std::initializer_list<ValueId> args, bool isSigned = false)
{
    const auto op = g.createTemporaryOperation(kind);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, isSigned, LogicDomain::TwoState, {}});
    for (const auto a : args) g.addOperand(op, a);
    g.addResult(op, v);
    return v;
}

ValueId addSlice(Graph& g, ValueId src, int64_t low, int32_t width)
{
    const auto v = addOp(g, grh::op::sliceStatic, width, {src});
    g.setAttr(g.valueDef(v), "sliceStart", low);
    g.setAttr(g.valueDef(v), "sliceEnd", low + width - 1);
    return v;
}

ValueId addZExt(Graph& g, ValueId src, int32_t width)
{
    const auto v = addOp(g, grh::op::assign, width, {src});
    g.setAttr(g.valueDef(v), "grhsim.zeroExtend", true);
    return v;
}

void buildAssemblyCircuit(Design& d)
{
    auto& g = d.createGraph("dut");
    d.markAsTop("dut");
    runPass(d, "grhsim-simplify-import");
    const auto u8 = addInput(g, "u8", 8);
    const auto a64 = addInput(g, "a64", 64);
    const auto b64 = addInput(g, "b64", 64);
    const auto s8 = addInput(g, "s8", 8, true);
    const auto one1 = addConst(g, 1, "1'h1");

    // 1. Cross-field nested concat slice: concat(concat(a64, u8), 1'b1)[1:0][1:1] -> u8[0:0].
    const auto innerC = addOp(g, grh::op::concat, 72, {a64, u8});
    const auto outerC = addOp(g, grh::op::concat, 73, {innerC, one1});
    const auto slice2 = addSlice(g, outerC, 0, 2);
    g.bindOutputPort("cross_bit", addSlice(g, slice2, 1, 1));

    // 2. Cross-field 16-bit slice spanning u8[7:4] and a64[11:0] out of 72-bit concat.
    g.bindOutputPort("cross_span", addSlice(g, innerC, 4, 16));

    // 3. _BitInt(65..68) zero-extend round-trips & high-only zero slices.
    const auto z8_65 = addZExt(g, u8, 65);
    g.bindOutputPort("zext_roundtrip", addSlice(g, z8_65, 0, 64));
    g.bindOutputPort("zext_high_zero", addSlice(g, z8_65, 64, 1));

    const auto z64_68 = addZExt(g, a64, 68);
    g.bindOutputPort("zext_68_64", addSlice(g, z64_68, 0, 64));

    // 4. PrefixView::UnsignedZeroExtend through arithmetic: (zext65(u8) + zext65(a64))[63:0].
    const auto za65 = addZExt(g, a64, 65);
    const auto zb65 = addZExt(g, b64, 65);
    const auto sum65 = addOp(g, grh::op::add, 65, {addZExt(g, u8, 65), za65});
    g.bindOutputPort("sum_low64", addSlice(g, sum65, 0, 64));

    // 5. Redundant 65-bit ZExt equality comparisons.
    g.bindOutputPort("eq_zext_pair", addOp(g, grh::op::eq, 1, {za65, zb65}));
    g.bindOutputPort("eq_zext_const_lo", addOp(g, grh::op::eq, 1, {za65, addConst(g, 65, "65'h1234")}));
    g.bindOutputPort("eq_zext_const_hi", addOp(g, grh::op::eq, 1, {za65, addConst(g, 65, "65'h10000000000000000")}));

    // 6. Negative safety: live carry bit from 65-bit add and signed widening must survive intact!
    const auto liveCarrySum = addOp(g, grh::op::add, 65, {a64, b64});
    g.bindOutputPort("live_carry", addSlice(g, liveCarrySum, 64, 1));
    const auto signedMul = addOp(g, grh::op::mul, 65, {a64, s8});
    g.bindOutputPort("signed_mul_lo", addSlice(g, signedMul, 0, 64));
}

void testAssemblyRewriteAndDifferential()
{
    Design ref;
    buildAssemblyCircuit(ref);

    Design opt;
    buildAssemblyCircuit(opt);
    runPass(opt, "grhsim-simplify-assembly");
    runPass(opt, "grhsim-simplify-share");
    runPass(opt, "grhsim-simplify-fold");
    runPass(opt, "grhsim-simplify-verify");
    runPass(opt, "grh.verify");

    const auto& gRef = *ref.findGraph("dut");
    const auto& gOpt = *opt.findGraph("dut");
    const auto diff = simplify::verifyDifferentialEquivalence(gRef, gOpt, 512, 0xCAFEBABE12345678ULL);
    require(diff.proven(), "Assembly-rewritten graph failed differential check: " + diff.reason);

    // Count wide (> 64-bit) values before vs after: should drop significantly!
    auto countWide = [](const Graph& g) {
        std::size_t n = 0;
        for (const auto v : g.values())
            if (g.valueWidth(v) > 64) ++n;
        return n;
    };
    const auto wideBefore = countWide(gRef);
    const auto wideAfter = countWide(gOpt);
    require(wideAfter < wideBefore,
            "Expected wide (>64-bit) values to shrink: before=" + std::to_string(wideBefore) +
                " after=" + std::to_string(wideAfter));

    // Verify high-only zero slice folded to constant 0 and out-of-range ZExt eq folded to constant 0.
    const auto hiZeroOut = gOpt.outputPortValue("zext_high_zero");
    require(gOpt.opKind(gOpt.valueDef(hiZeroOut)) == grh::op::constant,
            "High-only slice of zero-extend should fold to constant");
    const auto eqHiOut = gOpt.outputPortValue("eq_zext_const_hi");
    require(gOpt.opKind(gOpt.valueDef(eqHiOut)) == grh::op::constant,
            "eq(zext65(u64), 2^64) should fold to constant 0");
}

void testOhToUIntZeroCascadeAndZExtConst()
{
    auto build = [](Design& d) {
        auto& g = d.createGraph("oh_dut");
        d.markAsTop("oh_dut");
        runPass(d, "grhsim-simplify-import");
        const auto a = addInput(g, "a", 1);
        const auto b = addInput(g, "b", 1);
        const auto c = addInput(g, "c", 1);
        const auto x3 = addInput(g, "x3", 3);
        const auto z1 = addConst(g, 1, "1'h0");

        // Exact compute_node_1929 pattern 1: OHToUInt over 32b concat(13*0, b, a, 17*0).
        std::vector<ValueId> bits;
        for (int i = 0; i < 13; ++i) bits.push_back(z1);
        bits.push_back(b);
        bits.push_back(a);
        for (int i = 0; i < 17; ++i) bits.push_back(z1);
        const auto wide32Op = g.createTemporaryOperation(grh::op::concat);
        const auto wide32 = g.createTemporaryValue({ValueType::Logic, 32, false, LogicDomain::TwoState, {}});
        for (const auto bit : bits) g.addOperand(wide32Op, bit);
        g.addResult(wide32Op, wide32);

        const auto hi16 = addSlice(g, wide32, 16, 16);
        const auto lo16 = addSlice(g, wide32, 0, 16);
        const auto bit4 = addOp(g, grh::op::reduceOr, 1, {hi16});
        const auto or16 = addOp(g, grh::op::bitOr, 16, {hi16, lo16});

        const auto hi8 = addSlice(g, or16, 8, 8);
        const auto lo8 = addSlice(g, or16, 0, 8);
        const auto bit3 = addOp(g, grh::op::reduceOr, 1, {hi8});
        const auto or8 = addOp(g, grh::op::bitOr, 8, {hi8, lo8});

        const auto hi4 = addSlice(g, or8, 4, 4);
        const auto lo4 = addSlice(g, or8, 0, 4);
        const auto bit2 = addOp(g, grh::op::reduceOr, 1, {hi4});
        const auto or4 = addOp(g, grh::op::bitOr, 4, {hi4, lo4});

        const auto hi2 = addSlice(g, or4, 2, 2);
        const auto lo2 = addSlice(g, or4, 0, 2);
        const auto bit1 = addOp(g, grh::op::reduceOr, 1, {hi2});
        const auto or2 = addOp(g, grh::op::bitOr, 2, {hi2, lo2});

        const auto bit0 = addSlice(g, or2, 1, 1);

        // Chained nested concats like TopdownIQInfo futype packing:
        const auto c2 = addOp(g, grh::op::concat, 2, {bit1, bit0});
        const auto c3 = addOp(g, grh::op::concat, 3, {bit2, c2});
        const auto c4 = addOp(g, grh::op::concat, 4, {c, c3});
        const auto c5 = addOp(g, grh::op::concat, 5, {bit4, c4});
        g.bindOutputPort("o_futype", c5);
        g.bindOutputPort("o_bit3", bit3);

        // Exact compute_node_1929 pattern 2: bitOr(x3, zeroExtend(1'h0, 3)) -> x3.
        const auto zext3 = addZExt(g, z1, 3);
        const auto orZero = addOp(g, grh::op::bitOr, 3, {x3, zext3});
        g.bindOutputPort("o_or_zext_zero", orZero);
    };

    Design ref, opt;
    build(ref);
    build(opt);
    runPass(ref, "grhsim-simplify-normalize");

    runPass(opt, "grhsim-simplify-normalize");
    runPass(opt, "grhsim-simplify-canonical");
    runPass(opt, "grhsim-simplify-assembly");
    runPass(opt, "grhsim-simplify-wordmatch");
    runPass(opt, "grhsim-simplify-share");
    runPass(opt, "grhsim-simplify-fold");
    runPass(opt, "grhsim-simplify-verify");
    runPass(opt, "grh.verify");

    const auto& gRef = *ref.findGraph("oh_dut");
    const auto& gOpt = *opt.findGraph("oh_dut");
    const auto diff = simplify::verifyDifferentialEquivalence(gRef, gOpt, 1024, 0x1122334455667788ULL);
    require(diff.proven(), "OHToUInt zero-cascade failed differential check: " + diff.reason);

    // Verify massive op collapse (ref has ~26 ops; opt should collapse to <= 6 ops!).
    const auto opsBefore = gRef.operations().size();
    const auto opsAfter = gOpt.operations().size();
    require(opsAfter * 2 < opsBefore,
            "Expected OHToUInt zero-cascade op collapse (>2x): before=" + std::to_string(opsBefore) +
                " after=" + std::to_string(opsAfter));
    const auto bit3Out = gOpt.outputPortValue("o_bit3");
    require(gOpt.opKind(gOpt.valueDef(bit3Out)) == grh::op::constant,
            "o_bit3 must fold to constant 0");
    // Verify no sliceStatic remains at all!
    std::size_t remSlices = 0;
    for (const auto opId : gOpt.operations())
        if (gOpt.opKind(opId) == grh::op::sliceStatic) ++remSlices;
    require(remSlices == 0, "Expected 0 remaining sliceStatic ops in collapsed OHToUInt, got " +
                                std::to_string(remSlices));
}

void testP3WideSliceOnlyMuxAndShiftFolding()
{
    auto build = [](Design& d) {
        auto& g = d.createGraph("p3_asm_dut");
        d.markAsTop("p3_asm_dut");
        g.setMetadata(simplify::importMetadata, true);
        g.setMetadata("grhsim.model", std::string("event-staged"));

        const auto sel = addInput(g, "sel", 1);
        const auto a64 = addInput(g, "a64", 64);
        const auto b64 = addInput(g, "b64", 64);
        const auto c2 = addInput(g, "c2", 2);
        const auto d64 = addInput(g, "d64", 64);
        const auto e64 = addInput(g, "e64", 64);
        const auto f2 = addInput(g, "f2", 2);
        const auto idx3 = addInput(g, "idx3", 3);
        const auto idx4 = addInput(g, "idx4", 4);

        // 1a. Wide 130-bit zero-arm low-slice mux cascading into nested wide mux + wide add!
        const auto addT = addOp(g, grh::op::add, 130, {addOp(g, grh::op::concat, 130, {a64, b64, c2}),
                                                       addOp(g, grh::op::concat, 130, {d64, e64, f2})});
        const auto innerMux = addOp(g, grh::op::mux, 130, {sel, addT, addConst(g, 130, "130'h0")});
        const auto outerMux = addOp(g, grh::op::mux, 130, {sel, innerMux, addConst(g, 130, "130'h0")});
        g.bindOutputPort("o_low_mux_add", addSlice(g, outerMux, 0, 64));

        // 1b. Multi-user covering-interval wide mux ([99:66] and [89:70] fit in [99:66] = 34b <= 64b)!
        const auto catT = addOp(g, grh::op::concat, 130, {a64, b64, c2});
        const auto catF = addOp(g, grh::op::concat, 130, {d64, e64, f2});
        const auto wMux = addOp(g, grh::op::mux, 130, {sel, catT, catF});
        g.bindOutputPort("o_cov_a", addSlice(g, wMux, 66, 34));
        g.bindOutputPort("o_cov_b", addSlice(g, wMux, 70, 20));

        // 2. Constant-shift wide shl(a64, 64) sliced at [95:64] and [31:0], plus oversize 128-bit shift!
        const auto shlConst = addOp(g, grh::op::shl, 128, {a64, addConst(g, 8, "8'd64")});
        g.bindOutputPort("o_shl_hi", addSlice(g, shlConst, 64, 32));
        g.bindOutputPort("o_shl_lo", addSlice(g, shlConst, 0, 32));
        const auto shlOver = addOp(g, grh::op::shl, 128, {a64, addConst(g, 128, "128'h10000000000000000")});
        g.bindOutputPort("o_shl_over", addSlice(g, shlOver, 0, 32));

        // 3. Low-fanout shl(1, idx3) sliced at bit 5 (reachable) and bit 9 (unreachable -> 0)!
        const auto ohLow = addOp(g, grh::op::shl, 16, {addConst(g, 16, "16'h1"), idx3});
        g.bindOutputPort("o_oh5", addSlice(g, ohLow, 5, 1));
        g.bindOutputPort("o_oh9", addSlice(g, ohLow, 9, 1));

        // 4. High-fanout shl(1, idx4) with 6 slices -> must stay as shl!
        const auto ohHigh = addOp(g, grh::op::shl, 16, {addConst(g, 16, "16'h1"), idx4});
        for (int k = 0; k < 6; ++k)
            g.bindOutputPort("o_hi_oh_" + std::to_string(k), addSlice(g, ohHigh, k, 1));
    };

    Design ref, opt;
    build(ref);
    build(opt);
    runPass(ref, "grhsim-simplify-normalize");

    runPass(opt, "grhsim-simplify-normalize");
    runPass(opt, "grhsim-simplify-canonical");
    runPass(opt, "grhsim-simplify-assembly");
    runPass(opt, "grhsim-simplify-cheapen");
    runPass(opt, "grhsim-simplify-share");
    runPass(opt, "grhsim-simplify-fold");
    runPass(opt, "grhsim-simplify-verify");
    runPass(opt, "grh.verify");

    const auto& gRef = *ref.findGraph("p3_asm_dut");
    const auto& gOpt = *opt.findGraph("p3_asm_dut");
    const auto diff = simplify::verifyDifferentialEquivalence(gRef, gOpt, 1024, 0x33445566778899AAULL);
    require(diff.proven(), "P3 wide slice-only mux & shift folding diff failed: " + diff.reason);

    // Zero wide (>64b) values should remain!
    std::size_t wideVals = 0;
    std::string wideDesc;
    for (const auto v : gOpt.values()) {
        if (gOpt.valueWidth(v) > 64) {
            ++wideVals;
            const auto d = gOpt.valueDef(v);
            wideDesc += " w=" + std::to_string(gOpt.valueWidth(v)) +
                        "(op=" + (d ? gOpt.operationDisplayName(d) : "port") +
                        ",u=" + std::to_string(gOpt.valueUsers(v).size()) + ")";
        }
    }
    require(wideVals == 0, "Expected 0 wide (>64b) values left, got " + std::to_string(wideVals) + wideDesc);

    // Exactly 1 shl should remain (the high-fanout ohHigh; shlConst and ohLow eliminated!).
    std::size_t remShl = 0;
    std::string shlDesc;
    for (const auto opId : gOpt.operations()) {
        if (gOpt.opKind(opId) == grh::op::shl) {
            ++remShl;
            const auto r = gOpt.opResults(opId).front();
            const auto a0 = gOpt.opOperands(opId)[0];
            const auto d0 = gOpt.valueDef(a0);
            shlDesc += " " + gOpt.operationDisplayName(opId) + "(w=" + std::to_string(gOpt.valueWidth(r)) +
                       ",lhs=" + (d0 ? std::string(findOpDefinition(gOpt.opKind(d0))->name) : "port") +
                       ",u=" + std::to_string(gOpt.valueUsers(r).size()) + "[";
            for (const auto& u : gOpt.valueUsers(r))
                shlDesc += std::string(findOpDefinition(gOpt.opKind(u.operation))->name) + ",";
            shlDesc += "])";
        }
    }
    require(remShl == 1, "Expected exactly 1 remaining shl (ohHigh), got " + std::to_string(remShl) + shlDesc);

    // o_shl_lo and o_oh9 must fold to constant 0!
    require(gOpt.opKind(gOpt.valueDef(gOpt.outputPortValue("o_shl_lo"))) == grh::op::constant,
            "o_shl_lo must fold to constant 0");
    require(gOpt.opKind(gOpt.valueDef(gOpt.outputPortValue("o_oh9"))) == grh::op::constant,
            "o_oh9 must fold to constant 0");
}

void testRotatedSlices()
{
    Design ref, opt;
    for (auto* design : {&ref, &opt}) {
        auto& g = design->createGraph("rotate");
        design->markAsTop("rotate");
        const auto v = addInput(g, "v", 352);
        const auto low = addSlice(g, v, 0, 345);
        const auto high = addSlice(g, v, 345, 7);
        const auto rot = addOp(g, grh::op::concat, 352, {low, high});
        g.bindOutputPort("inside", addSlice(g, rot, 11, 9));
        g.bindOutputPort("across", addSlice(g, rot, 2, 9));
        g.bindOutputPort("head", addSlice(g, rot, 3, 1));
        g.bindOutputPort("tail", addSlice(g, rot, 351, 1));
        runPass(*design, "grhsim-simplify-import");
        runPass(*design, "grhsim-simplify-normalize");
    }
    require(runPass(opt, "grhsim-simplify-assembly", {"-columns"}), "expected nested slice rewrite");
    runPass(opt, "grhsim-simplify-verify");
    const auto& g = *opt.findGraph("rotate");
    const auto source = [&](std::string_view name) { return g.opOperands(g.valueDef(g.outputPortValue(name)))[0]; };
    require(source("inside") == g.inputPortValue("v") && source("head") == g.inputPortValue("v") &&
            source("tail") == g.inputPortValue("v"), "expected direct reads of rotated bits");
    require(g.opKind(g.valueDef(source("across"))) == grh::op::concat, "cross-boundary slice lost a part");
    const auto proof = simplify::verifyDifferentialEquivalence(*ref.findGraph("rotate"), g, 4096, 0x3412ULL);
    require(proof.proven(), "rotation mismatch: " + proof.reason);
}

void testDecoderTable()
{
    Design design;
    auto& g = design.createGraph("decode");
    design.markAsTop("decode");
    const auto input = addInput(g, "instruction", 10);
    for (unsigned j = 0; j < 2; ++j) {
        auto concat = g.createTemporaryOperation(grh::op::concat);
        auto vector = g.createTemporaryValue({ValueType::Logic, 512, false, LogicDomain::TwoState, {}});
        g.addResult(concat, vector);
        for (unsigned i = 0; i < 512; ++i) {
            const auto pattern = j ? i * 2 + 1 : (i * 37) % 1024;
            auto literal = addConst(g, 10, "10'd" + std::to_string(pattern));
            g.addOperand(concat, addOp(g, grh::op::eq, 1, {input, literal}));
        }
        g.bindOutputPort(j ? "odd" : "selected", addOp(g, grh::op::reduceOr, 1, {vector}));
    }
    runPass(design, "grhsim-simplify-import");
    runPass(design, "grhsim-simplify-normalize");
    require(runPass(design, "grhsim-simplify-assembly", {"-tables"}), "large decoder was not packed");
    runPass(design, "grhsim-simplify-verify");
    require(!runPass(design, "grhsim-simplify-assembly", {"-tables"}), "table pass not idempotent");
    // Interpret the emitted byte arrays independently, including their index bit order.
    for (unsigned x = 0; x < 1024; ++x) {
        const auto eval = [&](auto&& self, ValueId value) -> unsigned {
            if (value == g.inputPortValue("instruction")) return x;
            const auto id = g.valueDef(value);
            const auto args = g.opOperands(id);
            if (g.opKind(id) == grh::op::sliceStatic)
                return (self(self, args[0]) >> readAttribute<int64_t>(g, id, "sliceStart").value()) & 1;
            if (g.opKind(id) == grh::op::concat) {
                unsigned result = 0;
                for (auto arg : args) result = (result << g.valueWidth(arg)) | self(self, arg);
                return result;
            }
            require(g.opKind(id) == grh::op::sliceArray, "unexpected decoder node");
            const auto index = self(self, args[1]);
            const auto data = readAttribute<std::string>(g, g.valueDef(args[0]), "constValue").value();
            require(index < static_cast<unsigned>(g.valueShape(args[0]).front()), "decoder address overflow");
            return std::stoul(data.substr(data.size() - 2 * (index + 1), 2), nullptr, 16);
        };
        // 941 is the inverse of 37 modulo 1024.
        require(eval(eval, g.outputPortValue("selected")) == ((x * 941 % 1024) < 512), "decode mismatch");
        require(eval(eval, g.outputPortValue("odd")) == x % 2, "shared decode mismatch");
    }
}

void testByteRecords()
{
    for (bool aligned : {false, true}) {
        Design design;
        auto& g = design.createGraph("records");
        design.markAsTop("records");
        auto cat = g.createTemporaryOperation(grh::op::concat);
        auto result = g.createTemporaryValue({ValueType::Logic, 16 * 72, false, LogicDomain::TwoState, {}});
        g.addResult(cat, result);
        std::vector<ValueId> fields;
        for (int i = 0; i < 16; ++i) {
            const auto hi = addInput(g, "hi" + std::to_string(i), aligned ? 8 : 9);
            const auto lo = addInput(g, "lo" + std::to_string(i), aligned ? 64 : 63);
            fields.push_back(hi);
            fields.push_back(lo);
            g.addOperand(cat, addOp(g, grh::op::concat, 72, {hi, lo}));
        }
        g.bindOutputPort("packed", result);
        runPass(design, "grhsim-simplify-import");
        runPass(design, "grhsim-simplify-normalize");
        runPass(design, "grhsim-simplify-assembly", {"-columns"});
        runPass(design, "grhsim-simplify-verify");
        const auto& out = *design.findGraph("records");
        const auto args = out.opOperands(out.valueDef(out.outputPortValue("packed")));
        require(aligned ? std::ranges::equal(args, fields) : args.size() == 16, "unexpected record layout");
    }
}

void testIndexedSelect()
{
    enum class Case { Direct, Mask, Duplicate, Missing, WrongSeed, Mixed, Nonzero };
    for (const auto mode : {Case::Direct, Case::Mask, Case::Duplicate, Case::Missing,
                            Case::WrongSeed, Case::Mixed, Case::Nonzero}) {
        Design d;
        auto& g = d.createGraph("indexed");
        d.markAsTop("indexed");
        const auto key = addInput(g, "key", 3);
        const auto other = addInput(g, "other", 3);
        const auto one = addConst(g, 8, mode == Case::WrongSeed ? "8'd2" : "8'd1");
        const auto mask = addOp(g, grh::op::shl, 8, {one, key});
        const auto alt = addOp(g, grh::op::shl, 8, {one, other});
        const auto zero = addConst(g, 5, mode == Case::Nonzero ? "5'd1" : "5'd0");
        const auto ones = addConst(g, 5, "5'd31");
        std::array<ValueId, 8> rows;
        ValueId result{};
        for (int i = 0; i < (mode == Case::Missing ? 7 : 8); ++i) {
            const int slot = i ^ 5;
            rows[slot] = addInput(g, "d" + std::to_string(slot), 5);
            const auto bit = addSlice(g, mode == Case::Mixed && i == 3 ? alt : mask,
                                      mode == Case::Duplicate && i == 7 ? 5 : slot, 1);
            const auto leaf = mode == Case::Mask
                ? addOp(g, grh::op::bitAnd, 5, {addOp(g, grh::op::mux, 5, {bit, ones, zero}), rows[slot]})
                : addOp(g, grh::op::mux, 5, {bit, rows[slot], zero});
            result = result ? addOp(g, grh::op::bitOr, 5, {result, leaf}) : leaf;
        }
        g.bindOutputPort("result", result);
        runPass(d, "grhsim-simplify-import");
        runPass(d, "grhsim-simplify-normalize");
        runPass(d, "grhsim-simplify-assembly", {"-columns"});
        runPass(d, "grhsim-simplify-verify");
        const auto& out = *d.findGraph("indexed");
        const auto root = out.valueDef(out.outputPortValue("result"));
        if (mode != Case::Direct && mode != Case::Mask) {
            require(out.opKind(root) == grh::op::bitOr, "unsafe indexed select");
            continue;
        }
        require(out.opKind(root) == grh::op::sliceArray, "missing indexed select");
        const auto args = out.opOperands(root);
        require(args.size() == 2 && args[1] == key, "incorrect select index");
        const auto build = out.valueDef(args[0]);
        require(out.opKind(build) == grh::op::arrayCreate, "missing array");
        require(std::ranges::equal(out.opOperands(build), rows), "shuffled select rows");
    }
}

void testColumnPacking()
{
    for (const bool shuffle : {false, true}) {
        Design ref, opt;
        for (auto* d : {&ref, &opt}) {
            auto& g = d->createGraph("row");
            d->markAsTop("row");
            const auto select = addInput(g, "sel", 1);
            const auto a = addInput(g, "a", 64);
            const auto b = addInput(g, "b", 32);
            const auto enable = addInput(g, "enable", 1);
            const auto cat = g.createTemporaryOperation(grh::op::concat);
            const auto out = g.createTemporaryValue({ValueType::Logic, 32, false, LogicDomain::TwoState, {}});
            g.addResult(cat, out);
            for (int i = 31; i >= 0; --i) {
                const auto high = addSlice(g, a, i + 32, 1);
                const auto low = addSlice(g, a, i, 1);
                const auto pick = addOp(g, grh::op::mux, 1, {select, high, low});
                const auto bit = addSlice(g, b, shuffle ? i ^ 1 : i, 1);
                const auto masked = addOp(g, grh::op::bitAnd, 1, {enable, bit});
                g.addOperand(cat, addOp(g, grh::op::bitOr, 1, {pick, masked}));
                if (i == 7) g.bindOutputPort("shared", pick);
            }
            g.bindOutputPort("result", out);
            runPass(*d, "grhsim-simplify-import");
            runPass(*d, "grhsim-simplify-normalize");
        }
        require(runPass(opt, "grhsim-simplify-assembly", {"-columns"}), "could not pack mux columns");
        runPass(opt, "grhsim-simplify-verify");
        const auto& packed = *opt.findGraph("row");
        const auto kind = packed.opKind(packed.valueDef(packed.outputPortValue("result")));
        require(kind == (shuffle ? grh::op::concat : grh::op::assign), "unexpected column grouping");
        const auto proof = simplify::verifyDifferentialEquivalence(*ref.findGraph("row"), packed, 4096, 0xA532ULL);
        require(proof.proven(), "column packing mismatch: " + proof.reason);
    }
}

} // namespace

int main()
{
    try {
        testAssemblyRewriteAndDifferential();
        testColumnPacking();
        testIndexedSelect();
        testByteRecords();
        testRotatedSlices();
        testDecoderTable();
        testOhToUIntZeroCascadeAndZExtConst();
        testP3WideSliceOnlyMuxAndShiftFolding();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
