#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/equivalence.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace transform = wolvrix::lib::transform;
namespace simplify = transform::simplify;

void require(bool condition, std::string_view message)
{
    if (!condition) throw std::runtime_error(std::string(message));
}

uint64_t nextRng(uint64_t& s)
{
    s += 0x9E3779B97F4A7C15ULL;
    uint64_t z = s;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

void runPass(Design& design, std::string_view name, std::initializer_list<std::string_view> extra = {})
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
}

ValueId makeConst(Graph& g, int32_t width, uint64_t value)
{
    const auto op = g.createTemporaryOperation(grh::op::constant);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
    g.addResult(op, v);
    slang::SVInt bits(static_cast<slang::bitwidth_t>(width), value, false);
    g.setAttr(op, "constValue", bits.toString(slang::LiteralBase::Hex, true, width));
    return v;
}

ValueId makeOp(Graph& g, OperationKind kind, int32_t width, std::initializer_list<ValueId> args)
{
    const auto op = g.createTemporaryOperation(kind);
    const auto v = g.createTemporaryValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
    for (const auto a : args) g.addOperand(op, a);
    g.addResult(op, v);
    return v;
}

ValueId makeSlice(Graph& g, ValueId src, int64_t low, int32_t width)
{
    const auto v = makeOp(g, grh::op::sliceStatic, width, {src});
    g.setAttr(g.valueDef(v), "sliceStart", low);
    g.setAttr(g.valueDef(v), "sliceEnd", low + width - 1);
    return v;
}

ValueId makeZExt(Graph& g, ValueId src, int32_t width)
{
    const auto v = makeOp(g, grh::op::assign, width, {src});
    g.setAttr(g.valueDef(v), "grhsim.zeroExtend", true);
    return v;
}

// Build a deterministic random combinational DAG exercising Boolean identities,
// nested muxes, cross-field concats/slices, and 65..68-bit zero-extended ops.
void buildRandomDag(Design& d, uint64_t seed, bool wideMode)
{
    auto& g = d.createGraph("fuzz");
    d.markAsTop("fuzz");
    runPass(d, "grhsim-simplify-import");
    uint64_t rng = seed;

    std::vector<ValueId> bits;
    std::vector<ValueId> words;
    std::vector<ValueId> wides;

    const int numBits = wideMode ? 6 : 5;
    for (int i = 0; i < numBits; ++i) {
        const auto name = "b" + std::to_string(i);
        const auto v = g.createValue(g.internSymbol(name), {ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
        g.bindInputPort(name, v);
        bits.push_back(v);
    }

    const int32_t wordWidth = wideMode ? 64 : 2;
    const int32_t wideWidth = wideMode ? 66 : 4;
    const int numWords = wideMode ? 4 : 2;
    for (int i = 0; i < numWords; ++i) {
        const auto name = "w" + std::to_string(i);
        const auto v = g.createValue(g.internSymbol(name), {ValueType::Logic, wordWidth, false, LogicDomain::TwoState, {}});
        g.bindInputPort(name, v);
        words.push_back(v);
    }

    bits.push_back(makeConst(g, 1, 0));
    bits.push_back(makeConst(g, 1, 1));
    words.push_back(makeConst(g, wordWidth, 0));
    words.push_back(makeConst(g, wordWidth, nextRng(rng)));

    auto pick = [&](const std::vector<ValueId>& pool) {
        return pool[static_cast<std::size_t>(nextRng(rng) % pool.size())];
    };

    // Generate 30 random Boolean ops (including eq/ne/logicNot/bitNot/mux/and/or/xor).
    for (int step = 0; step < 30; ++step) {
        const auto r = nextRng(rng) % 10;
        ValueId out{};
        if (r == 0) out = makeOp(g, grh::op::bitNot, 1, {pick(bits)});
        else if (r == 1) out = makeOp(g, grh::op::logicNot, 1, {pick(bits)});
        else if (r == 2) out = makeOp(g, grh::op::bitAnd, 1, {pick(bits), pick(bits)});
        else if (r == 3) out = makeOp(g, grh::op::bitOr, 1, {pick(bits), pick(bits)});
        else if (r == 4) out = makeOp(g, grh::op::bitXor, 1, {pick(bits), pick(bits)});
        else if (r == 5) out = makeOp(g, grh::op::bitXnor, 1, {pick(bits), pick(bits)});
        else if (r == 6) out = makeOp(g, grh::op::eq, 1, {pick(bits), pick(bits)});
        else if (r == 7) out = makeOp(g, grh::op::ne, 1, {pick(bits), pick(bits)});
        else out = makeOp(g, grh::op::mux, 1, {pick(bits), pick(bits), pick(bits)});
        bits.push_back(out);
    }

    // Generate 20 random wide/assembly ops (zext, concat, sliceStatic, add/sub/bitOr, eq/ne).
    for (int step = 0; step < 20; ++step) {
        const auto r = nextRng(rng) % 7;
        if (r == 0) {
            wides.push_back(makeZExt(g, pick(words), wideWidth));
        } else if (r == 1) {
            const auto padW = wideWidth - wordWidth;
            wides.push_back(makeOp(g, grh::op::concat, wideWidth, {makeConst(g, padW, nextRng(rng) & 1ULL), pick(words)}));
        } else if (r == 2 && !wides.empty()) {
            const auto a = pick(wides);
            const auto b = pick(wides);
            wides.push_back(makeOp(g, (nextRng(rng) & 1) ? grh::op::add : grh::op::sub, wideWidth, {a, b}));
        } else if (r == 3 && !wides.empty()) {
            const auto a = pick(wides);
            words.push_back(makeSlice(g, a, 0, wordWidth));
        } else if (r == 4 && !wides.empty()) {
            const auto a = pick(wides);
            const auto maxStart = wideWidth - 1;
            const auto start = static_cast<int64_t>(nextRng(rng) % static_cast<uint64_t>(maxStart + 1));
            bits.push_back(makeSlice(g, a, start, 1));
        } else if (r == 5 && !wides.empty()) {
            const auto a = pick(wides);
            const auto b = pick(wides);
            bits.push_back(makeOp(g, (nextRng(rng) & 1) ? grh::op::eq : grh::op::ne, 1, {a, b}));
        } else {
            words.push_back(makeOp(g, grh::op::mux, wordWidth, {pick(bits), pick(words), pick(words)}));
        }
    }

    for (int i = 0; i < 4; ++i)
        g.bindOutputPort("ob" + std::to_string(i), bits[bits.size() - 1 - static_cast<std::size_t>(i)]);
    for (int i = 0; i < 3; ++i)
        g.bindOutputPort("ow" + std::to_string(i), words[words.size() - 1 - static_cast<std::size_t>(i)]);
    if (!wides.empty())
        g.bindOutputPort("owide", wides.back());
}

void runWave1Pipeline(Design& d)
{
    runPass(d, "grhsim-simplify-canonical");
    runPass(d, "grhsim-simplify-assembly");
    runPass(d, "grhsim-simplify-cheapen");
    runPass(d, "grhsim-simplify-share");
    runPass(d, "grhsim-simplify-fold", {"-require-dead-operation"});
    runPass(d, "grhsim-simplify-verify");
    runPass(d, "grh.verify");
}

void testV050WordOpsPreservationAndEquivalence()
{
    namespace sim = wolvrix::lib::dialect::grhsim;

    auto makeOpVec = [](Graph& g, OperationKind kind, int32_t width, const std::vector<ValueId>& args) {
        const auto op = g.createTemporaryOperation(kind);
        const auto v = g.createTemporaryValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
        for (const auto a : args) g.addOperand(op, a);
        g.addResult(op, v);
        return v;
    };
    auto makeSlice = [](Graph& g, ValueId src, int64_t hi, int64_t lo) {
        const auto op = g.createTemporaryOperation(grh::op::sliceStatic);
        const auto v = g.createTemporaryValue(
            {ValueType::Logic, static_cast<int32_t>(hi - lo + 1), false, LogicDomain::TwoState, {}});
        g.addOperand(op, src);
        g.addResult(op, v);
        g.setAttr(op, "sliceStart", lo);
        g.setAttr(op, "sliceEnd", hi);
        return v;
    };
    auto build = [&](Design& d) {
        auto& g = d.createGraph("v050_wordops");
        d.markAsTop("v050_wordops");
        auto in = [&](const char* name, int32_t w) {
            const auto v = g.createTemporaryValue({ValueType::Logic, w, false, LogicDomain::TwoState, {}});
            g.bindInputPort(name, v);
            return v;
        };
        const auto bits8 = in("bits8", 8);
        const auto sel2 = in("sel2", 2);
        const auto d0 = in("d0", 8);
        const auto d1 = in("d1", 8);
        const auto d2 = in("d2", 8);
        const auto d3 = in("d3", 8);
        const auto def4 = in("def4", 4);
        const auto x1 = in("x1", 1);
        const auto x2 = in("x2", 1);
        const auto x3 = in("x3", 1);

        // 1. Popcount idiom (sum of 8 sliced 1-bit values -> grhsim.popcount)
        std::vector<ValueId> sumTerms;
        for (int i = 0; i < 8; ++i) {
            const auto b = makeSlice(g, bits8, i, i);
            sumTerms.push_back(makeOp(g, grh::op::concat, 4, {makeConst(g, 3, 0), b}));
        }
        auto psum = sumTerms[0];
        for (std::size_t i = 1; i < sumTerms.size(); ++i)
            psum = makeOp(g, grh::op::add, 4, {psum, sumTerms[i]});
        g.bindOutputPort("o_pop", psum);

        // 2. CLZ idiom (descending priority mux on bits8[7..0] -> grhsim.clz)
        auto clzChain = def4;
        for (int i = 0; i < 8; ++i) {
            const auto b = makeSlice(g, bits8, i, i);
            clzChain = makeOp(g, grh::op::mux, 4, {b, makeConst(g, 4, static_cast<uint64_t>(7 - i)), clzChain});
        }
        g.bindOutputPort("o_clz", clzChain);

        // 3. CTZ + bitpack idiom (>= 8 non-contiguous priority bits -> grhsim.ctz(grhsim.bitpack(...)))
        auto ctzChain = def4;
        const std::vector<ValueId> nonContig{
            x1, makeSlice(g, bits8, 5, 5), x2, makeSlice(g, bits8, 1, 1), x3,
            makeSlice(g, bits8, 7, 7), makeSlice(g, bits8, 3, 3), makeSlice(g, bits8, 0, 0),
            makeSlice(g, bits8, 4, 4),
        };
        for (int i = static_cast<int>(nonContig.size()) - 1; i >= 0; --i) {
            ctzChain = makeOp(g, grh::op::mux, 4,
                              {nonContig[static_cast<std::size_t>(i)], makeConst(g, 4, static_cast<uint64_t>(i)), ctzChain});
        }
        g.bindOutputPort("o_ctz", ctzChain);

        // 4. oneHotMux idiom (decode sel2 -> 4 masked OR arms -> grhsim.oneHotMux),
        //    with one arm produced by a zero-extended add that ALSO has a narrow sliceStatic consumer
        //    (regression test: narrowExtendedPrefixes must demand full width for word-op operands!).
        const auto wideArm = makeOp(g, grh::op::add, 8, {d0, d1});
        const auto narrowSliceOfWideArm = makeSlice(g, wideArm, 3, 0);
        g.bindOutputPort("o_narrow_arm", narrowSliceOfWideArm);
        const std::array<ValueId, 4> data{wideArm, d1, d2, d3};
        ValueId ohAcc{};
        for (uint64_t k = 0; k < 4; ++k) {
            const auto hit = makeOp(g, grh::op::eq, 1, {sel2, makeConst(g, 2, k)});
            const auto arm = makeOp(g, grh::op::mux, 8, {hit, data[k], makeConst(g, 8, 0)});
            ohAcc = ohAcc ? makeOp(g, grh::op::bitOr, 8, {ohAcc, arm}) : arm;
        }
        // Surround with canonical + assembly idioms (sliceStatic(concat(ohAcc, 0)) + 1-bit mux)
        const auto wrapped = makeOp(g, grh::op::concat, 16, {ohAcc, makeConst(g, 8, 0)});
        const auto sliced = makeSlice(g, wrapped, 15, 8);
        const auto cond1b = makeOp(g, grh::op::mux, 1, {x1, makeConst(g, 1, 1), x2});
        g.bindOutputPort("o_oh", sliced);
        g.bindOutputPort("o_bool", cond1b);
        (void)makeOpVec;
    };

    Design ref, opt;
    build(ref);
    build(opt);
    runPass(ref, "grhsim-simplify-import");
    runPass(ref, "grhsim-simplify-normalize");

    runPass(opt, "grhsim-simplify-import");
    runPass(opt, "grhsim-simplify-normalize");
    // Reconstruct FIRST, then run our Stage-1 rewrites STRICTLY AFTER reconstruct!
    {
        std::string err;
        auto rec = transform::makePass("grhsim-reconstruct-idioms", {}, err);
        require(static_cast<bool>(rec), err);
        PassManager pm;
        pm.addPass(std::move(rec));
        PassDiagnostics diag;
        require(pm.run(opt, diag).success, "grhsim-reconstruct-idioms failed");
    }
    runPass(opt, "grhsim-simplify-fold", {"-require-dead-operation"});
    auto countWord = [](const Graph& g, OperationKind kind) {
        std::size_t n = 0;
        for (const auto opId : g.operations())
            if (g.opKind(opId) == kind) ++n;
        return n;
    };
    const auto* gOpt = opt.findGraph("v050_wordops");
    const std::size_t popBefore = countWord(*gOpt, sim::op::popcount);
    const std::size_t clzBefore = countWord(*gOpt, sim::op::clz);
    const std::size_t ctzBefore = countWord(*gOpt, sim::op::ctz);
    const std::size_t packBefore = countWord(*gOpt, sim::op::bitpack);
    const std::size_t ohBefore = countWord(*gOpt, sim::op::oneHotMux);
    require(popBefore == 1 && clzBefore == 1 && ctzBefore == 1 && packBefore == 1 && ohBefore == 1,
            "Expected all 5 v0.5.0 word ops after grhsim-reconstruct-idioms, got pop=" + std::to_string(popBefore) +
                " clz=" + std::to_string(clzBefore) + " ctz=" + std::to_string(ctzBefore) +
                " pack=" + std::to_string(packBefore) + " oh=" + std::to_string(ohBefore));

    runPass(opt, "grhsim-simplify-canonical");
    runPass(opt, "grhsim-simplify-assembly");
    runPass(opt, "grhsim-simplify-wordmatch", {"-mode=region"});
    runPass(opt, "grhsim-simplify-cheapen");
    runPass(opt, "grhsim-simplify-share");
    runPass(opt, "grhsim-simplify-fold", {"-require-dead-operation"});
    runPass(opt, "grhsim-partition-decode");
    runPass(opt, "grhsim-simplify-priority");
    {
        std::string err;
        auto rv = transform::makePass("grhsim-reconstruct-verify", {}, err);
        require(static_cast<bool>(rv), err);
        PassManager pm;
        pm.addPass(std::move(rv));
        PassDiagnostics diag;
        require(pm.run(opt, diag).success, "grhsim-reconstruct-verify failed");
    }
    runPass(opt, "grhsim-simplify-verify");
    runPass(opt, "grh.verify");

    require(countWord(*gOpt, sim::op::popcount) == popBefore, "popcount was lost!");
    require(countWord(*gOpt, sim::op::clz) == clzBefore, "clz was lost!");
    require(countWord(*gOpt, sim::op::ctz) == ctzBefore, "ctz was lost!");
    require(countWord(*gOpt, sim::op::bitpack) == packBefore, "bitpack was lost!");
    require(countWord(*gOpt, sim::op::oneHotMux) == ohBefore, "oneHotMux was lost!");

    // Bit-exact differential equivalence against the pre-reconstruct reference graph
    // exercises ALL 5 word-op evaluators in equivalence.cpp!
    const auto proof = simplify::verifyDifferentialEquivalence(
        *ref.findGraph("v050_wordops"), *gOpt, 1024, 0x5050FEEDBEEFULL, 12);
    require(proof.proven(), "v0.5.0 word-ops differential equivalence failed: " + proof.reason);
}

void testWidthParametricOneBitCounterexample()
{
    // Regression for Astra P0 #4 & P1 #8:
    //   x = 16-bit input, s = 1-bit input
    //   original    = mux(s, x, 16'h0000)
    //   replacement = x & s (width-mismatched 1-bit leaf in 16-bit BitAnd!)
    // Agree on bit 0 for all inputs, but differ on upper bits when x=0xFFFF, s=1!
    Design design;
    auto& g = design.createGraph("onebit_counterexample");
    const auto x = g.createTemporaryValue({ValueType::Logic, 16, false, LogicDomain::TwoState, {}});
    const auto s = g.createTemporaryValue({ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
    g.bindInputPort("x", x);
    g.bindInputPort("s", s);
    const auto zero = makeConst(g, 16, 0);
    const auto origRoot = makeOp(g, grh::op::mux, 16, {s, x, zero});

    simplify::ReplacementExpr repl;
    const auto lx = repl.addLeaf(x, 16, false);
    const auto ls = repl.addLeaf(s, 1, false);
    repl.root = repl.addBinary(simplify::ExprNode::Kind::BitAnd, lx, ls, 16, false);

    // Must NOT prove equivalence (must reject or return unsupported)!
    const auto res = simplify::verifyBooleanConeEquivalence(g, origRoot, repl, 12);
    require(!res.proven(), "Width-parametric equivalence must NOT prove mux(s, x, 0) == (x & 1-bit s)!");

    // Unknown replacement constant must NOT be silently flattened to 0 and proven!
    simplify::ReplacementExpr unkRepl;
    unkRepl.root = unkRepl.addConstant(slang::SVInt::fromString("16'hxxxx"));
    const auto resUnk = simplify::verifyBooleanConeEquivalence(g, origRoot, unkRepl, 12);
    require(!resUnk.proven(), "Unknown constant replacement must not be proven equivalent!");

    // Passing huge maxInputBits (>= 64) must not trigger UB shift!
    const auto resHuge = simplify::verifyBooleanConeEquivalence(g, origRoot, repl, 128);
    require(!resHuge.proven(), "Huge maxInputBits must stay safe and never prove an invalid rewrite!");
}

} // namespace

int main()
{
    try {
        // 20 exhaustive small-bitwidth circuits (<= 9 input bits -> all 512 assignments checked!)
        for (uint64_t trial = 0; trial < 20; ++trial) {
            const uint64_t seed = 0x10000000ULL + trial * 7919ULL;
            Design ref;
            buildRandomDag(ref, seed, false);

            Design opt;
            buildRandomDag(opt, seed, false);
            runWave1Pipeline(opt);

            const auto res = simplify::verifyDifferentialEquivalence(
                *ref.findGraph("fuzz"), *opt.findGraph("fuzz"), 256, seed, 12);
            require(res.proven(), "Exhaustive trial " + std::to_string(trial) + " failed: " + res.reason);
        }

        // 20 wide 64/66-bit circuits (512 deterministic + edge-case vectors each!)
        for (uint64_t trial = 0; trial < 20; ++trial) {
            const uint64_t seed = 0x20000000ULL + trial * 104729ULL;
            Design ref;
            buildRandomDag(ref, seed, true);

            Design opt;
            buildRandomDag(opt, seed, true);
            runWave1Pipeline(opt);

            const auto res = simplify::verifyDifferentialEquivalence(
                *ref.findGraph("fuzz"), *opt.findGraph("fuzz"), 512, seed, 12);
            require(res.proven(), "Wide trial " + std::to_string(trial) + " failed: " + res.reason);
        }
        testV050WordOpsPreservationAndEquivalence();
        testWidthParametricOneBitCounterexample();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
