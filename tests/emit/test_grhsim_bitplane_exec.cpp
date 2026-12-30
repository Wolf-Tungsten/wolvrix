#include "core/transform.hpp"
#include "../transform/grhsim_state_fixture.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace wolvrix::lib;
using namespace core;
namespace fs = std::filesystem;

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

namespace grh = dialect::grh;
using grhsim_test::StateFixture;

std::string execute(const fs::path& dir, bool packed) {
    fs::create_directories(dir);
    constexpr int width = 64;
    Design design;
    StateFixture f(design);
    auto& g = f.graph;
    const LogicalType word{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
    const auto a = f.input("a", word), b = f.input("b", word);
    const auto clk = f.input("clk"), en = f.input("en");
    for (int j = width - 1; j >= 0; --j) {
        const auto name = "q" + std::to_string(j);
        f.reg(name, j == width - 1 ? "1'b1" : "1'b0", f.bit);
        const auto q = g.createTemporaryValue(f.bit);
        g.setAttr(f.op(grh::op::registerReadPort, "r" + name, {}, q), "regSymbol", name);
        g.bindOutputPort(name, q);
        const auto slice = [&](ValueId src, std::string tag, int64_t bit) {
            const auto value = g.createTemporaryValue(f.bit);
            const auto op = f.op(grh::op::sliceStatic, tag + name, {src}, value);
            g.setAttr(op, "sliceStart", bit);
            g.setAttr(op, "sliceEnd", bit);
            return value;
        };
        const auto x = slice(a, "x", j);
        const auto y = slice(b, "y", j);
        const auto d = g.createTemporaryValue(f.bit);
        f.op(grh::op::bitXor, "d" + name, {x, y}, d);
        f.write("w" + name, name, 0, {en, d, clk});
        if (j == 3) {
            f.reg("gap");
            f.read("gap");
            f.write("wg", "gap", 0, {en, f.input("extra", f.byte), clk});
        }
    }
    // Exercise a direct slice with a non-zero starting bit and a 12-bit result.
    for (int i = 17; i >= 6; --i) {
        auto name = "s" + std::to_string(i);
        f.reg(name, "1'b0", f.bit);
        const auto q = g.createTemporaryValue(f.bit);
        g.setAttr(f.op(grh::op::registerReadPort, "r" + name, {}, q), "regSymbol", name);
        g.bindOutputPort(name, q);
        const auto d = g.createTemporaryValue(f.bit);
        const auto op = f.op(grh::op::sliceStatic, "src" + name, {b}, d);
        g.setAttr(op, "sliceStart", int64_t{i});
        g.setAttr(op, "sliceEnd", int64_t{i});
        f.write("w" + name, name, 0, {en, d, clk});
    }
    SessionStore session;
    const auto run = [&](std::string_view name, std::initializer_list<std::string_view> args = {}) {
        std::string message;
        std::vector<std::string_view> arguments(args);
        arguments.push_back("-gen-waveform=0");
        arguments.push_back("-gen-snapshot=1");
        auto pass = transform::makePass(name, arguments, message);
        require(bool(pass), message);
        PassManager manager(PassManagerOptions{.keepDeclaredSymbols = false, .session = &session});
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        const auto status = manager.run(design, diagnostics);
        for (const auto& entry : diagnostics.messages()) message += entry.message + "\n";
        require(status.success, std::string(name) + " " + message);
    };
    run("grhsim-simplify-import");
    run("grhsim-simplify-normalize");
    if (packed)
        run("grhsim-simplify-state", {"-bitplanes=1"});
    unsigned states = 0;
    for (auto op : g.operations()) states += g.opKind(op) == grh::op::registerDecl;
    require(states == (packed ? 3U : 77U), "Unexpected physical state count");
    run("grhsim-partition-decode");
    run("grhsim-simplify-verify");
    const auto threads = packed ? "-sim-threads=2" : "-sim-threads=1";
    run("grhsim-partition-cones", {"-in-memory", "-partition-mode=event-two-layer", "-capacity=8", threads});
    run("grhsim-partition-coarsen", {"-in-memory"});
    run("grhsim-partition-merge", {"-in-memory", threads, "-exact-wake-sources", "-same-activity"});
    run("grhsim-partition-verify-events", {"-in-memory"});
    run("grhsim-partition-local");
    run("grhsim-partition-shape", {"-dispatch=gsim-byte", "-elide-perf-counters=1"});
    run("grhsim-partition-verify-plan");
    run("grhsim-partition-skeleton", {"-dispatch=gsim-byte", "-elide-perf-counters=1"});
    run("grhsim-emit", {"-output=" + dir.string()});

    std::ofstream runner(dir / "runner.cpp");
    runner << R"cpp(#include "grhsim_dut.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <stdexcept>
int main() {
    GrhSIM_dut dut;
    dut.init();
    std::uint64_t expected = 1ULL << 63;
    unsigned gap = 0;
    std::uint64_t offset = 0;
    for (unsigned i = 0; i < 64; ++i) {
        dut.a = 1ULL << i;
        dut.b = i * 0x9e3779b97f4a7c15ULL;
        dut.extra = (i * 19 + 7) & 255;
        dut.en = i % 5 != 2;
        for (int level = 0; level <= 1; ++level) {
            dut.clk = level;
            dut.eval();
            if (level && dut.en) {
                expected = dut.a ^ dut.b;
                gap = dut.extra;
                offset = dut.b >> 6;
            }
            const bool output[] = {)cpp";
    for (int i = 0; i < width; ++i) runner << "dut.q" << i << ",";
    runner << R"cpp(};
            if (dut.gap != gap) return 1;
            for (int j = 0; j < 64; ++j)
                if (output[j] != bool((expected >> j) & 1)) return 2;
            const bool sliced[] = {)cpp";
    for (int i = 6; i <= 17; ++i) runner << "dut.s" << i << ",";
    runner << R"cpp(};
            for (int j = 0; j < 12; ++j)
                if (sliced[j] != bool((offset >> j) & 1)) return 3;
            if (i == 24 && level) {
                std::vector<unsigned char> image;
                dut.save_snapshot([&](void* p, std::size_t size) {
                    const auto* b = static_cast<unsigned char*>(p);
                    image.insert(image.end(), b, b + size);
                });
                dut.init();
                std::size_t pos = 0;
                dut.load_snapshot([&](void* p, std::size_t size) {
                    if (size > image.size() - pos) throw std::runtime_error("snapshot underflow");
                    std::memcpy(p, image.data() + pos, size);
                    pos += size;
                });
                if (pos != image.size()) return 4;
            }
            dut.dumpState(stdout);
        }
    }
}
)cpp";
    runner.close();
    std::ofstream(dir / "check.mk")
        << "include Makefile\n.PHONY: check\ncheck: $(ARCHIVE)\n"
        << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) runner.cpp $(ARCHIVE) -o runner\n"
        << "\t./runner > dump.txt\n";
    const auto cmd = "make -C \"" + dir.string() + "\" -f check.mk -j4 CXX=clang++ check";
    require(std::system(cmd.c_str()) == 0, "Model execution failed for " + dir.string());
    std::ifstream file(dir / "dump.txt", std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

std::string executeMultiFeature(const fs::path& dir, bool packed, int simThreads) {
    fs::create_directories(dir);
    constexpr int W = 16;
    constexpr int WC = 12;
    Design design;
    StateFixture f(design);
    auto& g = f.graph;
    const LogicalType word32{ValueType::Logic, 32, false, LogicDomain::TwoState, {}};
    const LogicalType word16{ValueType::Logic, W, false, LogicDomain::TwoState, {}};
    const LogicalType addr5{ValueType::Logic, 5, false, LogicDomain::TwoState, {}};
    const auto clk = f.input("clk");
    const auto we = f.input("we");
    const auto clr = f.input("clr");
    const auto rst = f.input("rst");
    const auto mode = f.input("mode");
    const auto enB = f.input("en_b");
    const auto enC = f.input("en_c");
    const auto waddr = f.input("waddr", addr5);
    const auto din = f.input("din", word32);
    const auto clrMask = f.input("clr_mask", word16);
    const auto extra = f.input("extra", f.byte);
    const auto zero = f.literal("z1", f.bit, "1'b0");
    const auto one = f.literal("o1", f.bit, "1'b1");

    auto slice1 = [&](ValueId src, std::string tag, int64_t bit) {
        const auto v = g.createTemporaryValue(f.bit);
        const auto op = f.op(grh::op::sliceStatic, std::move(tag), {src}, v);
        g.setAttr(op, "sliceStart", bit);
        g.setAttr(op, "sliceEnd", bit);
        return v;
    };

    // Cohort A: 16 entries, init=0xa55a, 3 ordered writers (one-hot eq + masked clear + sync reset),
    // uniform-select mux, nested binary concat tree, OR/AND(~q)/XOR reductions.
    std::vector<ValueId> qa(W), nqa(W);
    for (int k = W - 1; k >= 0; --k) {
        const auto name = "bankA$ent_" + std::to_string(k) + "_v";
        const bool initBit = ((0xa55aU >> k) & 1U) != 0;
        f.reg(name, initBit ? "1'b1" : "1'b0", f.bit);
        const auto q = g.createTemporaryValue(f.bit);
        g.setAttr(f.op(grh::op::registerReadPort, "rqa_" + std::to_string(k), {}, q), "regSymbol", name);
        qa[k] = q;
        const auto nq = g.createTemporaryValue(f.bit);
        f.op(grh::op::bitNot, "nqa_" + std::to_string(k), {q}, nq);
        nqa[k] = nq;

        const auto ck = f.literal("cka_" + std::to_string(k), addr5, "5'd" + std::to_string(k));
        const auto eqk = g.createTemporaryValue(f.bit);
        f.op(grh::op::eq, "eqa_" + std::to_string(k), {waddr, ck}, eqk);
        const auto en0 = g.createTemporaryValue(f.bit);
        f.op(grh::op::bitAnd, "ena0_" + std::to_string(k), {we, eqk}, en0);
        const auto db = slice1(din, "da_" + std::to_string(k), k);
        const auto d0 = g.createTemporaryValue(f.bit);
        f.op(grh::op::mux, "dma_" + std::to_string(k), {mode, db, nq}, d0);

        const auto cb = slice1(clrMask, "ca_" + std::to_string(k), k);
        const auto en1 = g.createTemporaryValue(f.bit);
        f.op(grh::op::bitAnd, "ena1_" + std::to_string(k), {clr, cb}, en1);

        f.write("wa0_" + std::to_string(k), name, 0, {en0, d0, clk});
        f.write("wa1_" + std::to_string(k), name, 1, {en1, zero, clk});
        f.write("wa2_" + std::to_string(k), name, 2, {rst, zero, clk});

        if (k == 5) {
            f.reg("gap");
            f.read("gap");
            f.write("wgap", "gap", 0, {enB, extra, clk});
        }
    }

    // Cohort B: 16 entries, offset one-hot (waddr == 16 + k), general per-lane mux,
    // cross-cohort feedback (qa_k ^ qb_k), plus partial masked non-zero reset pattern!
    std::vector<ValueId> qb(W);
    for (int k = 0; k < W; ++k) {
        const auto name = "bankB$ent_" + std::to_string(k) + "_v";
        f.reg(name, "1'b0", f.bit);
        const auto q = g.createTemporaryValue(f.bit);
        g.setAttr(f.op(grh::op::registerReadPort, "rqb_" + std::to_string(k), {}, q), "regSymbol", name);
        qb[k] = q;
        g.bindOutputPort("qb" + std::to_string(k), q);

        const auto ck = f.literal("ckb_" + std::to_string(k), addr5, "5'd" + std::to_string(16 + k));
        const auto selk = g.createTemporaryValue(f.bit);
        f.op(grh::op::eq, "eqb_" + std::to_string(k), {waddr, ck}, selk);
        const auto db = slice1(din, "db_" + std::to_string(k), 16 + k);
        const auto xab = g.createTemporaryValue(f.bit);
        f.op(grh::op::bitXor, "xab_" + std::to_string(k), {qa[k], q}, xab);
        const auto d0 = g.createTemporaryValue(f.bit);
        f.op(grh::op::mux, "dmb_" + std::to_string(k), {selk, db, xab}, d0);

        const auto cb = slice1(clrMask, "cb_" + std::to_string(k), k);
        const auto en1 = g.createTemporaryValue(f.bit);
        f.op(grh::op::bitAnd, "enb1_" + std::to_string(k), {rst, cb}, en1);

        f.write("wb0_" + std::to_string(k), name, 0, {enB, d0, clk});
        f.write("wb1_" + std::to_string(k), name, 1, {en1, (k & 1) ? one : zero, clk});
    }

    // Cohort C: 12-bit shift register (run-coalesced bitpack self-feedback).
    std::vector<ValueId> qc(WC);
    for (int k = 0; k < WC; ++k) {
        const auto name = "shiftC$s_" + std::to_string(k);
        f.reg(name, (k == 0) ? "1'b1" : "1'b0", f.bit);
        const auto q = g.createTemporaryValue(f.bit);
        g.setAttr(f.op(grh::op::registerReadPort, "rqc_" + std::to_string(k), {}, q), "regSymbol", name);
        qc[k] = q;
        g.bindOutputPort("qc" + std::to_string(k), q);
    }
    const auto din0 = slice1(din, "dc_in0", 0);
    for (int k = 0; k < WC; ++k) {
        const auto name = "shiftC$s_" + std::to_string(k);
        f.write("wc0_" + std::to_string(k), name, 0, {enC, k == 0 ? din0 : qc[k - 1], clk});
    }

    // Forward read-user collapses on Cohort A: binary concat tree + OR / AND(~q) / XOR reductions.
    std::vector<ValueId> catLv = qa;
    int catIdx = 0;
    while (catLv.size() > 1) {
        std::vector<ValueId> next;
        for (std::size_t i = 0; i < catLv.size(); i += 2) {
            const LogicalType ty{ValueType::Logic, g.valueWidth(catLv[i]) + g.valueWidth(catLv[i + 1]),
                                 false, LogicDomain::TwoState, {}};
            const auto v = g.createTemporaryValue(ty);
            f.op(grh::op::concat, "catA_" + std::to_string(catIdx++), {catLv[i + 1], catLv[i]}, v);
            next.push_back(v);
        }
        catLv = std::move(next);
    }
    g.bindOutputPort("packed_a", catLv.front());

    ValueId anyA = qa[0], emptyA = nqa[0], parA = qa[0];
    for (int k = 1; k < W; ++k) {
        const auto vo = g.createTemporaryValue(f.bit);
        f.op(grh::op::bitOr, "ora_" + std::to_string(k), {anyA, qa[k]}, vo);
        anyA = vo;
        const auto va = g.createTemporaryValue(f.bit);
        f.op(grh::op::bitAnd, "anda_" + std::to_string(k), {emptyA, nqa[k]}, va);
        emptyA = va;
        const auto vx = g.createTemporaryValue(f.bit);
        f.op(grh::op::bitXor, "xora_" + std::to_string(k), {parA, qa[k]}, vx);
        parA = vx;
    }
    g.bindOutputPort("any_a", anyA);
    g.bindOutputPort("empty_a", emptyA);
    g.bindOutputPort("par_a", parA);

    SessionStore session;
    const auto run = [&](std::string_view name, std::initializer_list<std::string_view> args = {}) {
        std::string message;
        std::vector<std::string_view> arguments(args);
        arguments.push_back("-gen-waveform=0");
        arguments.push_back("-gen-snapshot=1");
        auto pass = transform::makePass(name, arguments, message);
        require(bool(pass), message);
        PassManager manager(PassManagerOptions{.keepDeclaredSymbols = false, .session = &session});
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        const auto status = manager.run(design, diagnostics);
        for (const auto& entry : diagnostics.messages()) message += entry.message + "\n";
        require(status.success, std::string(name) + " " + message);
    };
    run("grhsim-simplify-import");
    run("grhsim-simplify-normalize");
    if (packed) {
        run("grhsim-simplify-state", {"-bitplanes=1"});
        run("grhsim-simplify-fold", {"-require-dead-operation"});
    }
    unsigned states = 0;
    for (auto op : g.operations()) states += g.opKind(op) == grh::op::registerDecl;
    require(states == (packed ? 5U : 45U), "Unexpected physical state count in multi-feature bitplane exec");
    run("grhsim-partition-decode");
    run("grhsim-simplify-verify");
    const std::string threadsArg = "-sim-threads=" + std::to_string(simThreads);
    run("grhsim-partition-cones", {"-in-memory", "-partition-mode=event-two-layer", "-capacity=8", threadsArg});
    run("grhsim-partition-coarsen", {"-in-memory"});
    run("grhsim-partition-merge", {"-in-memory", threadsArg, "-exact-wake-sources", "-same-activity"});
    run("grhsim-partition-verify-events", {"-in-memory"});
    run("grhsim-partition-local");
    run("grhsim-partition-shape", {"-dispatch=gsim-byte", "-elide-perf-counters=1"});
    run("grhsim-partition-verify-plan");
    run("grhsim-partition-skeleton", {"-dispatch=gsim-byte", "-elide-perf-counters=1"});
    run("grhsim-emit", {"-output=" + dir.string()});

    std::ofstream runner(dir / "runner.cpp");
    runner << R"cpp(#include "grhsim_dut.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <stdexcept>
int main() {
    GrhSIM_dut dut;
    dut.init();
    std::uint16_t expA = 0xa55aU;
    std::uint16_t expB = 0U;
    std::uint16_t expC = 1U;
    unsigned expGap = 0U;
    for (unsigned i = 0; i < 64; ++i) {
        dut.we = (i % 4 != 0);
        dut.clr = (i % 7 == 3);
        dut.rst = (i % 19 == 18);
        dut.mode = (i % 3 != 0);
        dut.en_b = (i % 5 != 1);
        dut.en_c = (i % 2 == 0);
        dut.waddr = (i * 5 + 3) & 31U;
        dut.din = (i * 0x9e3779b9U) ^ 0x5a5a3c3cU;
        dut.clr_mask = static_cast<std::uint16_t>((i * 257U + 13U) & 0xffffU);
        dut.extra = (i * 29U + 11U) & 0xffU;
        for (int level = 0; level <= 1; ++level) {
            dut.clk = level;
            dut.eval();
            if (level) {
                std::uint16_t nextA = expA;
                std::uint16_t nextB = expB;
                std::uint16_t nextC = expC;
                if (dut.we && dut.waddr < 16U) {
                    const std::uint16_t bit = static_cast<std::uint16_t>(1U << dut.waddr);
                    const bool d = dut.mode ? (((dut.din >> dut.waddr) & 1U) != 0) : ((expA & bit) == 0);
                    if (d) nextA |= bit; else nextA &= ~bit;
                }
                if (dut.clr) nextA &= static_cast<std::uint16_t>(~dut.clr_mask);
                if (dut.rst) nextA = 0U;

                if (dut.en_b) {
                    nextB = static_cast<std::uint16_t>(expA ^ expB);
                    if (dut.waddr >= 16U && dut.waddr < 32U) {
                        const unsigned lane = dut.waddr - 16U;
                        const std::uint16_t bit = static_cast<std::uint16_t>(1U << lane);
                        if ((dut.din >> dut.waddr) & 1U) nextB |= bit; else nextB &= ~bit;
                    }
                    expGap = dut.extra;
                }
                if (dut.rst) {
                    const std::uint16_t oddMask = 0xaaaaU;
                    nextB = static_cast<std::uint16_t>((nextB & ~dut.clr_mask) | (oddMask & dut.clr_mask));
                }
                if (dut.en_c) {
                    nextC = static_cast<std::uint16_t>(((expC << 1) | (dut.din & 1U)) & 0xfffU);
                }
                expA = nextA;
                expB = nextB;
                expC = nextC;
            }
            if (dut.packed_a != expA) return 10;
            if (dut.any_a != (expA != 0)) return 11;
            if (dut.empty_a != (expA == 0)) return 12;
            if (dut.par_a != (__builtin_parity(expA) != 0)) return 13;
            if (dut.gap != expGap) return 14;
            const bool outB[] = {)cpp";
    for (int k = 0; k < W; ++k) runner << "dut.qb" << k << ",";
    runner << R"cpp(};
            for (int k = 0; k < 16; ++k)
                if (outB[k] != bool((expB >> k) & 1U)) return 15;
            const bool outC[] = {)cpp";
    for (int k = 0; k < WC; ++k) runner << "dut.qc" << k << ",";
    runner << R"cpp(};
            for (int k = 0; k < 12; ++k)
                if (outC[k] != bool((expC >> k) & 1U)) return 16;
            if (i == 29 && level) {
                std::vector<unsigned char> image;
                dut.save_snapshot([&](void* p, std::size_t size) {
                    const auto* b = static_cast<unsigned char*>(p);
                    image.insert(image.end(), b, b + size);
                });
                dut.init();
                std::size_t pos = 0;
                dut.load_snapshot([&](void* p, std::size_t size) {
                    if (size > image.size() - pos) throw std::runtime_error("snapshot underflow");
                    std::memcpy(p, image.data() + pos, size);
                    pos += size;
                });
                if (pos != image.size()) return 17;
            }
            dut.dumpState(stdout);
        }
    }
}
)cpp";
    runner.close();
    std::ofstream(dir / "check.mk")
        << "include Makefile\n.PHONY: check\ncheck: $(ARCHIVE)\n"
        << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) runner.cpp $(ARCHIVE) -o runner\n"
        << "\t./runner > dump.txt\n";
    const auto cmd = "make -C \"" + dir.string() + "\" -f check.mk -j4 CXX=clang++ check";
    require(std::system(cmd.c_str()) == 0, "Multi-feature model execution failed for " + dir.string());
    std::ifstream file(dir / "dump.txt", std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
} // namespace

int main() {
    try {
        const auto dir = fs::path(WOLVRIX_BITPLANE_ARTIFACTS) / "grhsim-bitplane-exec";
        const auto reference = execute(dir / "scalar", false);
        require(std::count(reference.begin(), reference.end(), '\n') == 128 * 77, "Incomplete scalar dump");
        require(reference.starts_with("q63=1\nq62=0\n") && reference.find("q3=0\ngap=0\nq2=0\n") != reference.npos,
                "Unexpected scalar declaration order or initialization");
        require(execute(dir / "packed", true) == reference, "Packed dump differs from scalar model");

        const auto refMulti = executeMultiFeature(dir / "multi_scalar", false, 1);
        require(std::count(refMulti.begin(), refMulti.end(), '\n') == 128 * 45, "Incomplete multi-feature scalar dump");
        require(executeMultiFeature(dir / "multi_packed_2t", true, 2) == refMulti,
                "Multi-feature 2T packed dump differs from scalar model");
        require(executeMultiFeature(dir / "multi_packed_4t", true, 4) == refMulti,
                "Multi-feature 4T packed dump differs from scalar model");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
