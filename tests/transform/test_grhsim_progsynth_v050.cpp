#include "core/attributes.hpp"
#include "core/load.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-emit/skeleton.hpp"
#include "transform/grhsim-partition/local.hpp"
#include "transform/grhsim-progsynth/cost-model.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"
#include "transform/grhsim-progsynth/local-synth.hpp"
#include "transform/grhsim-progsynth/route-coalesce.hpp"
#include "transform/pass_factory.hpp"

#include <array>
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <vector>

using namespace wolvrix::lib;
using namespace core;
namespace op = dialect::grh::op;
namespace sim = dialect::grhsim;
namespace ps = transform::progsynth;
namespace part = transform::partition;

namespace {

void require(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(std::string("FAIL: ") + msg);
}

// 1. Test Zen-4 cost model & constant-LUT oneHotMux BMI1 folding (`idiom-emit.hpp`)
void testCostModelAndOneHotFolding() {
    ps::Zen4KernelCostModel cm;
    require(!cm.shouldPackDiscreteCtz(3), "ctz3 discrete should not pack");
    require(!cm.shouldPackDiscreteCtz(7), "ctz7 discrete should not pack");
    require(cm.shouldPackDiscreteCtz(8), "ctz8 discrete should pack");
    require(cm.shouldLowerDiscretePopToSum(9), "pop9 discrete should lower to add tree");
    require(cm.shouldLowerDiscretePopToSum(29), "pop29 discrete should lower to add tree");
    require(!cm.evaluateWideByteNonZero(8).profitable, "8 bytes below threshold");
    require(cm.evaluateWideByteNonZero(16).profitable, "16 bytes profitable");
    require(cm.evaluateWideByteNonZero(64).profitable, "64 bytes profitable");
    require(cm.evaluateMatrixSimd(16, 16, false, false, false).profitable, "16x16 mux1h matrix profitable");
    require(cm.evaluateSharedPerm(8, 19, false, false).profitable, "8x19 shared-perm profitable");

    // Test all 4 oneHotMux constant folds + negative general LUT case:
    {
        std::array<std::uint64_t, 4> prefixVals{0, 1, 3, 7};
        std::array<std::string, 4> spells{"0ULL", "1ULL", "3ULL", "7ULL"};
        auto folded = ps::tryEmitFoldedOneHotMuxConst("sel", 4, "std::uint8_t", "0U", prefixVals, spells);
        require(folded.has_value() && folded->find("(grh_m & (0ULL - grh_m)) - 1ULL") != std::string::npos,
                "prefix mask fold expected");
    }
    {
        std::array<std::uint64_t, 4> sameVals{0xFFULL, 0xFFULL, 0xFFULL, 0xFFULL};
        std::array<std::string, 4> spells{"0xffULL", "0xffULL", "0xffULL", "0xffULL"};
        auto folded = ps::tryEmitFoldedOneHotMuxConst("sel", 4, "std::uint8_t", "0U", sameVals, spells);
        require(folded.has_value() && folded->find("0xffULL") != std::string::npos,
                "all-same constant fold expected");
    }
    {
        std::array<std::uint64_t, 4> oneHotVals{1, 2, 4, 8};
        std::array<std::string, 4> spells{"1ULL", "2ULL", "4ULL", "8ULL"};
        auto folded = ps::tryEmitFoldedOneHotMuxConst("sel", 4, "std::uint8_t", "0U", oneHotVals, spells);
        require(folded.has_value() && folded->find("grh_m & (0ULL - grh_m)") != std::string::npos,
                "one-hot BLSI fold expected");
    }
    {
        std::array<std::uint64_t, 4> idVals{0, 1, 2, 3};
        std::array<std::string, 4> spells{"0ULL", "1ULL", "2ULL", "3ULL"};
        auto folded = ps::tryEmitFoldedOneHotMuxConst("sel", 4, "std::uint8_t", "0U", idVals, spells);
        require(folded.has_value() && folded->find("__builtin_ctzll") != std::string::npos,
                "identity ctz fold expected");
    }
    {
        std::array<std::uint64_t, 4> generalVals{6, 7, 4, 9};
        std::array<std::string, 4> spells{"6ULL", "7ULL", "4ULL", "9ULL"};
        auto folded = ps::tryEmitFoldedOneHotMuxConst("sel", 4, "std::uint8_t", "0U", generalVals, spells);
        require(!folded.has_value(), "general LUT must not fold");
    }
}

// 2. Test P2.3 P-RouteCoalesce (strict zero-gap contiguity, direct shift detection, atomic safety!)
void testRouteCoalesce() {
    // 8 contiguous bytes from same uint64_t grh_active_mask_X -> 1x grh_progsynth_or_u64!
    std::string code8 =
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[100], static_cast<std::uint8_t>((grh_active_mask_1_2) >> 0));\n"
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[101], static_cast<std::uint8_t>((grh_active_mask_1_2) >> 8));\n"
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[102], static_cast<std::uint8_t>((grh_active_mask_1_2) >> 16));\n"
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[103], static_cast<std::uint8_t>((grh_active_mask_1_2) >> 24));\n"
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[104], static_cast<std::uint8_t>((grh_active_mask_1_2) >> 32));\n"
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[105], static_cast<std::uint8_t>((grh_active_mask_1_2) >> 40));\n"
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[106], static_cast<std::uint8_t>((grh_active_mask_1_2) >> 48));\n"
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[107], static_cast<std::uint8_t>((grh_active_mask_1_2) >> 56));\n";
    auto st8 = ps::coalesceLocalOrBytesInCode(code8);
    require(st8.rmwsSaved == 7 && st8.directShiftWordStores == 1, "8-byte direct shift should coalesce to 1 u64");
    require(code8.find("grh_progsynth_or_u64(&grh_incoming_[100], static_cast<std::uint64_t>(grh_active_mask_1_2));") != std::string::npos,
            "expected direct u64 mask OR");

    // Zero-gap guarantee + atomic Sync::orByte barrier preservation!
    std::string codeGap =
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[10], a);\n"
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[12], b);\n" // gap at 11 -> MUST NOT coalesce!
        "    Sync::orByte(active_[11], c);\n"                           // atomic -> MUST NOT touch!
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[20], static_cast<std::uint8_t>((m) >> 16));\n"
        "    grh_runtime::Sync<false>::orByte(grh_incoming_[21], static_cast<std::uint8_t>((m) >> 24));\n";
    auto stGap = ps::coalesceLocalOrBytesInCode(codeGap);
    require(stGap.rmwsSaved == 1 && stGap.directShiftWordStores == 1, "only contiguous 20..21 should coalesce");
    require(codeGap.find("grh_runtime::Sync<false>::orByte(grh_incoming_[10], a);") != std::string::npos, "10 untouched");
    require(codeGap.find("grh_runtime::Sync<false>::orByte(grh_incoming_[12], b);") != std::string::npos, "12 untouched");
    require(codeGap.find("Sync::orByte(active_[11], c);") != std::string::npos, "atomic untouched");
    require(codeGap.find("grh_progsynth_or_u16(&grh_incoming_[20], static_cast<std::uint16_t>(static_cast<std::uint64_t>(m) >> 16U));") != std::string::npos,
            "20..21 direct u16 shift");

    // Across ModelStatement vector (e.g., separate statements emitted by skeleton.cpp)
    std::vector<transform::emit::ModelStatement> stmts;
    stmts.emplace_back("    grh_runtime::Sync<false>::orByte(grh_incoming_[50], e0);\n");
    stmts.emplace_back("    grh_runtime::Sync<false>::orByte(grh_incoming_[51], e1);\n");
    stmts.emplace_back("    grh_runtime::Sync<false>::orByte(grh_incoming_[52], e2);\n");
    stmts.emplace_back("    grh_runtime::Sync<false>::orByte(grh_incoming_[53], e3);\n");
    auto stVec = ps::coalesceLocalOrBytesInStatements(stmts);
    require(stVec.rmwsSaved == 3 && stVec.wordStoresEmitted == 1, "4 separate stmts -> 1 u32 store");
    require(stmts[0].code.find("grh_progsynth_or_u32(&grh_incoming_[50],") != std::string::npos, "expected u32");
    require(stmts[1].code.empty() && stmts[2].code.empty() && stmts[3].code.empty(), "merged stmts cleared");
}

// 3. Test P2.1a (`idioms.cpp` cost-gate discrete ctz4 vs ctz8 + balanced-tree PE)
void testIdiomsCostGateAndBalancedTree() {
    Design design;
    auto& g = design.createGraph("top");
    design.markAsTop("top");
    auto mkIn = [&](std::string_view name, int w) {
        auto v = g.createValue(g.internSymbol(name), {ValueType::Logic, w, false, LogicDomain::TwoState, {}});
        g.bindInputPort(name, v);
        return v;
    };
    auto mkOp = [&](OperationKind k, int w, std::initializer_list<ValueId> args) {
        auto d = g.createTemporaryOperation(k);
        for (auto a : args) g.addOperand(d, a);
        auto v = g.createValue(g.internSymbol("v" + std::to_string(d.index)),
                               {ValueType::Logic, w, false, LogicDomain::TwoState, {}});
        g.addResult(d, v);
        return v;
    };
    auto mkConst = [&](int w, uint64_t val) {
        auto v = mkOp(op::constant, w, {});
        g.setAttr(g.valueDef(v), "constValue", std::to_string(w) + "'d" + std::to_string(val));
        return v;
    };

    // 4 discrete 1-bit inputs -> priority encoder (MUST NOT bitpack+ctz!)
    ValueId d4[4];
    for (int i = 0; i < 4; ++i) d4[i] = mkIn("d4_" + std::to_string(i), 1);
    ValueId pe4 = mkConst(3, 4);
    for (int i = 3; i >= 0; --i) pe4 = mkOp(op::mux, 3, {d4[i], mkConst(3, i), pe4});
    g.bindOutputPort("pe4", pe4);

    // 8 discrete 1-bit inputs -> priority encoder (MUST bitpack+ctz!)
    ValueId d8[8];
    for (int i = 0; i < 8; ++i) d8[i] = mkIn("d8_" + std::to_string(i), 1);
    ValueId pe8 = mkConst(4, 8);
    for (int i = 7; i >= 0; --i) pe8 = mkOp(op::mux, 4, {d8[i], mkConst(4, i), pe8});
    g.bindOutputPort("pe8", pe8);

    // 4-bit contiguous balanced binary-tree PE: mux(b0|b1, mux(b0, 0, 1), mux(b2, 2, mux(b3, 3, 4)))
    auto x = mkIn("x4", 4);
    ValueId xb[4];
    for (int i = 0; i < 4; ++i) {
        xb[i] = mkOp(op::sliceStatic, 1, {x});
        g.setAttr(g.valueDef(xb[i]), "sliceStart", int64_t(i));
        g.setAttr(g.valueDef(xb[i]), "sliceEnd", int64_t(i));
    }
    auto loOr = mkOp(op::bitOr, 1, {xb[0], xb[1]});
    auto loTree = mkOp(op::mux, 3, {xb[0], mkConst(3, 0), mkConst(3, 1)});
    auto hiTree = mkOp(op::mux, 3, {xb[2], mkConst(3, 2), mkOp(op::mux, 3, {xb[3], mkConst(3, 3), mkConst(3, 4)})});
    auto balPe = mkOp(op::mux, 3, {loOr, loTree, hiTree});
    g.bindOutputPort("balPe", balPe);

    SessionStore session;
    auto runPass = [&](std::string_view name) {
        std::string err;
        auto pass = transform::makePass(name, {}, err);
        if (!pass) throw std::runtime_error(err);
        PassManager pm(PassManagerOptions{.session = &session});
        pm.addPass(std::move(pass));
        PassDiagnostics diag;
        auto st = pm.run(design, diag);
        if (!st.success) throw std::runtime_error(std::string(name) + " failed");
    };
    runPass("grhsim-reconstruct-idioms");
    runPass("grhsim-reconstruct-verify");

    require(g.opKind(g.valueDef(pe4)) == op::mux, "4-arm discrete PE must stay mux (no bitpack)");
    require(g.opKind(g.valueDef(pe8)) == sim::op::ctz, "8-arm discrete PE must become ctz");
    require(g.opKind(g.valueDef(balPe)) == sim::op::ctz, "4-bit balanced binary-tree PE must become ctz");
}

// 4. Test P2.1b (`LocalDiscretePopSum` + `LocalSmallPriority`), P2.2 (`LocalMatrixSimd`), P2.4 (`LocalWideByteNonZero`)
void testLocalPlanners() {
    Design design;
    auto& g = design.createGraph("local_test");
    design.markAsTop("local_test");
    auto mkIn = [&](std::string_view name, int w) {
        auto v = g.createValue(g.internSymbol(name), {ValueType::Logic, w, false, LogicDomain::TwoState, {}});
        g.bindInputPort(name, v);
        return v;
    };
    auto mkOp = [&](OperationKind k, int w, std::initializer_list<ValueId> args) {
        auto d = g.createTemporaryOperation(k);
        for (auto a : args) g.addOperand(d, a);
        auto v = g.createValue(g.internSymbol("v" + std::to_string(d.index)),
                               {ValueType::Logic, w, false, LogicDomain::TwoState, {}});
        g.addResult(d, v);
        return v;
    };
    auto mkConst = [&](int w, uint64_t val) {
        auto v = mkOp(op::constant, w, {});
        g.setAttr(g.valueDef(v), "constValue", std::to_string(w) + "'d" + std::to_string(val));
        return v;
    };

    // 4a. Discrete bitpack(9) -> popcount
    std::vector<ValueId> popBits;
    for (int i = 0; i < 9; ++i) popBits.push_back(mkIn("pb_" + std::to_string(i), 1));
    auto packPopOp = g.createTemporaryOperation(sim::op::bitpack);
    for (auto b : popBits) g.addOperand(packPopOp, b);
    auto packPopVal = g.createValue(g.internSymbol("packPop"), {ValueType::Logic, 9, false, LogicDomain::TwoState, {}});
    g.addResult(packPopOp, packPopVal);
    auto popVal = mkOp(sim::op::popcount, 4, {packPopVal});
    g.bindOutputPort("pop_out", popVal);

    // 4b. Discrete bitpack(4) -> ctz
    auto packCtzOp = g.createTemporaryOperation(sim::op::bitpack);
    for (int i = 0; i < 4; ++i) g.addOperand(packCtzOp, popBits[i]);
    auto packCtzVal = g.createValue(g.internSymbol("packCtz"), {ValueType::Logic, 4, false, LogicDomain::TwoState, {}});
    g.addResult(packCtzOp, packCtzVal);
    auto ctzVal = mkOp(sim::op::ctz, 3, {packCtzVal, mkConst(3, 4)});
    g.bindOutputPort("ctz_out", ctzVal);

    // 4c. Wide 256-bit `_BitInt` with 32 byte-lane `!= 0` checks
    auto wideIn = mkIn("wide256", 256);
    auto z8 = mkConst(8, 0);
    for (int b = 0; b < 32; ++b) {
        auto sl = mkOp(op::sliceStatic, 8, {wideIn});
        g.setAttr(g.valueDef(sl), "sliceStart", int64_t(b * 8));
        g.setAttr(g.valueDef(sl), "sliceEnd", int64_t(b * 8 + 7));
        auto nz = mkOp(op::ne, 1, {sl, z8});
        g.bindOutputPort("nz_" + std::to_string(b), nz);
    }

    // 4d. 8x8 Mux1H matrix (8 shared selects x 8 outputs)
    ValueId sels[8];
    for (int r = 0; r < 8; ++r) sels[r] = mkIn("sel_" + std::to_string(r), 1);
    for (int c = 0; c < 8; ++c) {
        ValueId acc{};
        for (int r = 0; r < 8; ++r) {
            auto d = mkIn("m_" + std::to_string(r) + "_" + std::to_string(c), 8);
            auto term = mkOp(op::mux, 8, {sels[r], d, z8});
            acc = (r == 0) ? term : mkOp(op::bitOr, 8, {acc, term});
        }
        g.bindOutputPort("mat_" + std::to_string(c), acc);
    }

    // 4e. Chisel OHToUInt(32-bit -> 5-bit binary fold)
    auto ohIn = mkIn("oh32", 32);
    auto z16 = mkConst(16, 0), z4 = mkConst(4, 0), z2 = mkConst(2, 0);
    auto sl = [&](ValueId src, int lo, int hi) {
        auto v = mkOp(op::sliceStatic, hi - lo + 1, {src});
        g.setAttr(g.valueDef(v), "sliceStart", int64_t(lo));
        g.setAttr(g.valueDef(v), "sliceEnd", int64_t(hi));
        return v;
    };
    auto hi16 = sl(ohIn, 16, 31), lo16 = sl(ohIn, 0, 15);
    auto b4 = mkOp(op::ne, 1, {hi16, z16});
    auto f16 = mkOp(op::bitOr, 16, {hi16, lo16});
    auto hi8 = sl(f16, 8, 15), lo8 = sl(f16, 0, 7);
    auto b3 = mkOp(op::ne, 1, {hi8, z8});
    auto f8 = mkOp(op::bitOr, 8, {hi8, lo8});
    auto hi4 = sl(f8, 4, 7), lo4 = sl(f8, 0, 3);
    auto b2 = mkOp(op::ne, 1, {hi4, z4});
    auto f4 = mkOp(op::bitOr, 4, {hi4, lo4});
    auto hi2 = sl(f4, 2, 3), lo2 = sl(f4, 0, 1);
    auto b1 = mkOp(op::ne, 1, {hi2, z2});
    auto f2 = mkOp(op::bitOr, 2, {hi2, lo2});
    auto b0 = sl(f2, 1, 1);
    auto c1 = mkOp(op::concat, 2, {b1, b0});
    auto c2 = mkOp(op::concat, 3, {b2, c1});
    auto c3 = mkOp(op::concat, 4, {b3, c2});
    auto ohOut = mkOp(op::concat, 5, {b4, c3});
    g.bindOutputPort("oh_out", ohOut);

    // Build a single Node containing all ops in topological order
    part::Node node;
    node.kind = part::NodeKind::Combinational;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> pos;
    for (auto opId : g.operations()) {
        pos.emplace(opId, node.members.size());
        node.members.push_back(opId);
    }
    part::LocalNode plan;
    plan.members.resize(node.members.size());
    part::LocalStats stats;
    std::unordered_set<ValueId, ValueIdHash> emptyVals;
    std::unordered_set<OperationId, OperationIdHash> emptyOps;
    std::vector<std::size_t> emptyIdx;

    ps::planLocalDiscreteIdioms(g, node, emptyVals, pos, emptyIdx, emptyIdx, emptyVals, emptyVals, emptyOps, plan, stats);
    ps::planLocalOhToUInt(g, node, emptyVals, pos, emptyIdx, emptyIdx, emptyVals, emptyVals, emptyOps, plan, stats);
    ps::planLocalWideByteNonZero(g, node, emptyVals, pos, emptyIdx, emptyIdx, emptyVals, emptyVals, emptyOps, plan, stats);
    ps::planLocalMatrixSimd(g, node, emptyVals, pos, emptyIdx, emptyIdx, emptyVals, emptyVals, emptyOps, plan, stats);

    require(stats.discretePopSums == 1, "expected 1 LocalDiscretePopSum");
    require(plan.members[pos.at(packPopOp)].omit, "packPopOp must be omitted");
    require(stats.smallPriorities == 1, "expected 1 LocalSmallPriority");
    require(plan.members[pos.at(packCtzOp)].omit, "packCtzOp must be omitted");
    require(stats.ohToUInts == 1, "expected 1 LocalOhToUInt");
    require(plan.members[pos.at(g.valueDef(f16))].omit && plan.members[pos.at(g.valueDef(b0))].omit,
            "interior OHToUInt fold ops must be omitted");
    require(stats.wideByteNonZeros == 1 && stats.wideByteNonZeroLanes == 32,
            "expected 1 LocalWideByteNonZero covering 32 lanes");
    require(stats.matrixSimds == 1 && stats.matrixSimdOutputs == 8,
            "expected 1 LocalMatrixSimd covering 8 outputs");
}

// 5. Compile & execute the actual emitted runtime helpers (`kProgsynthRuntimeHelpers`)
//    with Clang-22 -O3 -march=znver4 + PROT_NONE guard page!
void testRuntimeHelpersBitExactAndProtNone() {
    const auto tmpDir =
        (std::getenv("TMPDIR") ? std::filesystem::path(std::getenv("TMPDIR"))
                               : std::filesystem::temp_directory_path()) /
        "wolvrix_progsynth_v050_test";
    std::filesystem::create_directories(tmpDir);
    const auto cppPath = tmpDir / "harness.cpp";
    const auto binPath = tmpDir / "harness";

    std::ofstream f(cppPath);
    f << "#include <cstdint>\n#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n"
      << "#include <immintrin.h>\n#include <sys/mman.h>\n#include <unistd.h>\n\n";
    f << ps::progsynthAllRuntimeHelpers() << "\n";
    f << R"HARNESS(
int main() {
    // 1. Test grh_progsynth_wide_byte_nz_mask on _BitInt(256) and _BitInt(512) + PROT_NONE tail!
    unsigned _BitInt(256) w256 = 0;
    uint8_t ref[32]{};
    for (int i = 0; i < 32; ++i) {
        ref[i] = (i % 3 == 0 || i == 31) ? static_cast<uint8_t>(i * 7 + 1) : 0;
    }
    std::memcpy(&w256, ref, 32);
    uint64_t got256 = grh_progsynth_wide_byte_nz_mask(&w256, 0, 32);
    uint64_t exp256 = 0;
    for (int i = 0; i < 32; ++i) exp256 |= uint64_t(ref[i] != 0) << i;
    if (got256 != exp256) { printf("w256 mismatch: got=0x%lx exp=0x%lx\n", got256, exp256); return 1; }

    // PROT_NONE guard page right after 19 bytes to prove zero OOB over-read!
    long pg = sysconf(_SC_PAGESIZE);
    void* mem = mmap(nullptr, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return 2;
    if (mprotect(static_cast<char*>(mem) + pg, pg, PROT_NONE) != 0) return 3;
    uint8_t* tail = static_cast<uint8_t*>(mem) + pg - 19;
    uint64_t expTail = 0;
    for (int i = 0; i < 19; ++i) {
        tail[i] = (i == 0 || i == 7 || i == 18) ? 0xA5 : 0;
        expTail |= uint64_t(tail[i] != 0) << i;
    }
    uint64_t gotTail = grh_progsynth_wide_byte_nz_mask(tail, 0, 19);
    if (gotTail != expTail) { printf("PROT_NONE tail mismatch\n"); return 4; }

    // 2. Test grh_progsynth_mat_mux1h_u8 & dot1b & shared_data on non-power-of-2 shapes right against PROT_NONE!
    uint8_t sels[13], mat[13 * 19], out[19], expOut[19]{};
    for (int r = 0; r < 13; ++r) sels[r] = (r * 5 + 1) & 1;
    for (int i = 0; i < 13 * 19; ++i) mat[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
    for (int r = 0; r < 13; ++r)
        for (int c = 0; c < 19; ++c)
            if (sels[r]) expOut[c] |= mat[r * 19 + c];
    uint8_t* matTail = static_cast<uint8_t*>(mem) + pg - 13 * 19;
    std::memcpy(matTail, mat, 13 * 19);
    grh_progsynth_mat_mux1h_u8(sels, matTail, out, 13, 19);
    if (std::memcmp(out, expOut, 19) != 0) { printf("mux1h mismatch\n"); return 5; }

    // 3. Test grh_progsynth_load_perm_u8 against PROT_NONE!
    uint8_t perm[19], dstPerm[19];
    for (int i = 0; i < 19; ++i) perm[i] = static_cast<uint8_t>((i * 7) % 19);
    grh_progsynth_load_perm_u8(tail, perm, dstPerm, 19);
    for (int i = 0; i < 19; ++i)
        if (dstPerm[i] != tail[perm[i]]) { printf("perm mismatch at %d\n", i); return 6; }

    // 4. Test grh_progsynth_or_u16 / u32 / u64!
    uint8_t buf[16]{};
    grh_progsynth_or_u64(&buf[0], 0x0102030405060708ULL);
    grh_progsynth_or_u32(&buf[8], 0x11223344U);
    grh_progsynth_or_u16(&buf[12], 0x5566U);
    if (buf[0] != 0x08 || buf[7] != 0x01 || buf[8] != 0x44 || buf[11] != 0x11 || buf[12] != 0x66 || buf[13] != 0x55) {
        printf("or_u* mismatch\n"); return 7;
    }
    // 5. Exhaustive verification of grh_progsynth_ohtouint_u32 & u64 on 0, all one-hot, and multi-hot!
    auto refOh32 = [](uint32_t x) -> uint8_t {
        uint8_t r = 0;
        for (uint32_t i = 0; i < 32; ++i) if ((x >> i) & 1U) r |= static_cast<uint8_t>(i);
        return r;
    };
    if (grh_progsynth_ohtouint_u32(0) != 0) return 8;
    for (uint32_t i = 0; i < 32; ++i)
        if (grh_progsynth_ohtouint_u32(1U << i) != i) return 9;
    uint32_t rng = 0x12345678U;
    for (int t = 0; t < 4096; ++t) {
        rng = rng * 1664525U + 1013904223U;
        if (grh_progsynth_ohtouint_u32(rng) != refOh32(rng)) return 10;
    }
    auto refOh64 = [](uint64_t x) -> uint8_t {
        uint8_t r = 0;
        for (uint64_t i = 0; i < 64; ++i) if ((x >> i) & 1ULL) r |= static_cast<uint8_t>(i);
        return r;
    };
    if (grh_progsynth_ohtouint_u64(0) != 0) return 11;
    for (uint64_t i = 0; i < 64; ++i)
        if (grh_progsynth_ohtouint_u64(1ULL << i) != i) return 12;
    uint64_t rng64 = 0xCAFEBABE12345678ULL;
    for (int t = 0; t < 4096; ++t) {
        rng64 = rng64 * 6364136223846793005ULL + 1442695040888963407ULL;
        if (grh_progsynth_ohtouint_u64(rng64) != refOh64(rng64)) return 13;
    }
    munmap(mem, 2 * pg);
    return 0;
}
)HARNESS";
    f.close();

    std::string cxx = "clang++";
#ifdef WOLVRIX_CXX
    if (std::string(WOLVRIX_CXX).size() > 0 && std::filesystem::exists(WOLVRIX_CXX))
        cxx = WOLVRIX_CXX;
#endif
    const std::string cmd = "TMPDIR=" + tmpDir.string() + " \"" + cxx + "\"" +
                            " -O3 -march=native -std=c++20 \"" + cppPath.string() + "\"" +
                            " -o \"" + binPath.string() + "\" && \"" + binPath.string() + "\"";
    require(std::system(cmd.c_str()) == 0, "compiled AVX-512 + PROT_NONE runtime helper harness failed");
}

} // namespace

int main() try {
    testCostModelAndOneHotFolding();
    testRouteCoalesce();
    testIdiomsCostGateAndBalancedTree();
    testLocalPlanners();
    testRuntimeHelpersBitExactAndProtNone();
    std::cout << "[PASS] test_grhsim_progsynth_v050: all 5 suites PASSED (cost/onehot, route-coalesce, idioms, local planners, AVX-512+PROT_NONE)\n";
    return 0;
} catch (const std::exception& ex) {
    std::cerr << ex.what() << "\n";
    return 1;
}
