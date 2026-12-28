#include "core/load.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/local.hpp"
#include "transform/grhsim-progsynth/decode-dictionary.hpp"
#include "transform/grhsim-progsynth/histogram.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"
#include "transform/grhsim-progsynth/masked-pop-matrix.hpp"
#include "transform/grhsim-progsynth/segment-tile.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform::partition;
using namespace wolvrix::lib::transform::progsynth;
namespace op = wolvrix::lib::dialect::grh::op;
namespace sim = wolvrix::lib::dialect::grhsim;

void require(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(1);
    }
}

OperationId addOp(Graph& g, OperationKind kind, const std::vector<ValueId>& operands,
                  const std::vector<ValueId>& results) {
    const auto id = g.createOperation(kind, g.makeInternalOpSym());
    for (const auto v : operands) g.addOperand(id, v);
    for (const auto v : results) g.addResult(id, v);
    return id;
}

ValueId makeVal(Graph& g, int32_t width) {
    return g.createValue(g.makeInternalValSym(), width, false, ValueType::Logic, {}, LogicDomain::TwoState);
}

ValueId makeConst(Graph& g, int32_t width, const std::string& literal, std::vector<OperationId>* members = nullptr) {
    const auto v = makeVal(g, width);
    const auto opId = addOp(g, op::constant, {}, {v});
    g.setAttr(opId, "constValue", literal);
    if (members) members->push_back(opId);
    return v;
}

// Compile caller TU with `-mno-avx512f` (ZERO `<immintrin.h>`, ZERO `_mm512_`!) and
// runtime TU ONCE with `kProgsynthRuntimeSource`, link, and execute!
void compileAndRunCpp(const std::string& tag, const std::string& cppBody) {
    namespace fs = std::filesystem;
    const fs::path workDir =
        (std::getenv("TMPDIR") ? fs::path(std::getenv("TMPDIR")) : fs::temp_directory_path()) /
        "wolvrix_progsynth_p3_test";
    std::error_code ec;
    fs::create_directories(workDir, ec);
    const fs::path hdrPath = workDir / "ps_rt.hpp";
    const fs::path rtPath = workDir / "ps_rt.cpp";
    const fs::path rtObjPath = workDir / "ps_rt.o";
    const fs::path srcPath = workDir / (tag + ".cpp");
    const fs::path objPath = workDir / (tag + ".o");
    const fs::path binPath = workDir / (tag + ".bin");

    {
        std::ofstream out(hdrPath);
        require(out.good(), "open " + hdrPath.string());
        out << "#pragma once\n"
            << "#include <cstddef>\n#include <cstdint>\n#include <cstring>\n"
            << kProgsynthRuntimeHeader << "\n";
    }
    {
        std::ofstream out(rtPath);
        require(out.good(), "open " + rtPath.string());
        out << "#include \"ps_rt.hpp\"\n" << kProgsynthRuntimeSource << "\n";
    }
    {
        std::ofstream out(srcPath);
        require(out.good(), "open " + srcPath.string());
        // Caller TU deliberately does NOT include `<immintrin.h>`!
        out << "#include \"ps_rt.hpp\"\n"
            << "#include <sys/mman.h>\n"
            << "#include <unistd.h>\n"
            << "#include <cstdint>\n"
            << "#include <cstring>\n"
            << "#include <cstdio>\n"
            << "#include <cstdlib>\n"
            << "#include <vector>\n\n"
            << cppBody << "\n";
    }

    std::string cxx = "clang++";
#ifdef WOLVRIX_CXX
    if (std::string(WOLVRIX_CXX).size() > 0 && fs::exists(WOLVRIX_CXX))
        cxx = WOLVRIX_CXX;
#endif
    const std::string clangOnlyFlags =
        (cxx.find("clang") != std::string::npos) ? " -mllvm -x86-cmov-converter=false" : "";
    // Compile BOTH runtime TU and caller TU with `-mno-avx512f` (`GRH_PS_AVX512_FN` activates AVX-512 in runtime TU!).
    const std::string cmd =
        "TMPDIR=" + workDir.string() + " \"" + cxx + "\"" +
        " -std=c++20 -O3 -march=native -mno-avx512f" + clangOnlyFlags +
        " -Wall -Wextra -Wno-unused-function -I\"" + workDir.string() + "\"" +
        " -c \"" + rtPath.string() + "\" -o \"" + rtObjPath.string() + "\"" +
        " && TMPDIR=" + workDir.string() + " \"" + cxx + "\"" +
        " -std=c++20 -O3 -march=native -mno-avx512f" + clangOnlyFlags +
        " -Wall -Wextra -Wno-unused-function -I\"" + workDir.string() + "\"" +
        " -c \"" + srcPath.string() + "\" -o \"" + objPath.string() + "\"" +
        " && TMPDIR=" + workDir.string() + " \"" + cxx + "\"" +
        " \"" + objPath.string() + "\" \"" + rtObjPath.string() + "\" -o \"" + binPath.string() + "\"" +
        " && \"" + binPath.string() + "\"";
    const int rc = std::system(cmd.c_str());
    require(rc == 0, "compiled -mno-avx512f caller + out-of-line AVX-512 runtime test failed for " + tag);
}

// =============================================================================
// Test 1: P3E.1 LocalMaskedPopMatrix (Stride-1 64x29 + Interleave-2 2x32x29
//         + negative multi-use DCE + compiled AVX-512 PROT_NONE execution)
// =============================================================================
void testP3E1MaskedPopMatrix() {
    // 1a. Stride-1: 29 shared 1-bit selectors, 64 outputs, each popcount(bitpack(bitAnd(sel_r, d_{r,c})))
    {
        Design design;
        auto& g = design.createGraph("pop_stride1");
        constexpr std::size_t K = 29;
        constexpr std::size_t M = 64;
        std::vector<ValueId> sels(K);
        for (std::size_t r = 0; r < K; ++r) {
            sels[r] = makeVal(g, 1);
            g.bindInputPort("s_" + std::to_string(r), sels[r]);
        }
        std::vector<ValueId> data(K * M);
        for (std::size_t r = 0; r < K; ++r) {
            for (std::size_t c = 0; c < M; ++c) {
                data[r * M + c] = makeVal(g, 1);
                g.bindInputPort("d_" + std::to_string(r) + "_" + std::to_string(c), data[r * M + c]);
            }
        }

        Schedule sched;
        sched.partitionMode = PartitionMode::Legacy;
        Node node;
        node.kind = NodeKind::Combinational;

        // Also create one extra multi-use observer on bitAnd(0, 0) to verify DCE safety!
        ValueId sharedAnd00{};
        std::vector<ValueId> outs(M);
        for (std::size_t c = 0; c < M; ++c) {
            std::vector<ValueId> terms(K);
            for (std::size_t r = 0; r < K; ++r) {
                terms[r] = makeVal(g, 1);
                node.members.push_back(addOp(g, op::bitAnd, {sels[r], data[r * M + c]}, {terms[r]}));
                if (c == 0 && r == 0) sharedAnd00 = terms[r];
            }
            const auto packed = makeVal(g, static_cast<int32_t>(K));
            node.members.push_back(addOp(g, sim::op::bitpack, terms, {packed}));
            outs[c] = makeVal(g, 6);
            node.members.push_back(addOp(g, sim::op::popcount, {packed}, {outs[c]}));
            g.bindOutputPort("y_" + std::to_string(c), outs[c]);
            sched.cones.visible.push_back(outs[c]);
        }
        // Multi-use observer on sharedAnd00 (MUST NOT be omitted!).
        g.bindOutputPort("obs_and00", sharedAnd00);
        sched.cones.visible.push_back(sharedAnd00);

        sched.nodes.push_back(std::move(node));
        LocalOptions opts;
        const auto plan = buildLocalPlan(g, sched, opts, 1);

        require(plan.stats.maskedPopMatrices == 1, "P3E.1 stride-1 expected 1 matrix");
        require(plan.stats.maskedPopMatrixOutputs == M, "P3E.1 stride-1 expected 64 outputs");
        require(plan.stats.discretePopSums == 0, "P3E.1 should consume before discretePopSum");
        const auto& ln = plan.nodes[0];
        require(ln.maskedPopMatrices.size() == 1, "LocalNode maskedPopMatrices size == 1");
        const auto& pm = ln.maskedPopMatrices[0];
        require(!pm.interleave2 && pm.numTerms == K && pm.numOutputs == M, "stride-1 metadata");
        // Verify sharedAnd00 (member 0) was NOT omitted while other bitAnds & bitpacks WERE omitted!
        require(!ln.members[0].omit, "visible bitAnd(0,0) must NOT be omitted");
        require(ln.members[1].omit, "single-use bitAnd(1,0) should be omitted");
        require(ln.members[K].omit, "single-use bitpack(0) should be omitted");

        // Verify emitMaskedPopMatrix produces the direct 4-acc AVX-512 kernel!
        std::vector<std::string> s0e(K), s1e, de(K * M);
        for (std::size_t r = 0; r < K; ++r) {
            s0e[r] = "sel0[" + std::to_string(r) + "]";
            for (std::size_t c = 0; c < M; ++c)
                de[r * M + c] = "pool[" + std::to_string(r * 64 + c) + "]";
        }
        const auto code = emitMaskedPopMatrix(0, pm, s0e, s1e, de);
        require(code.find("grh_progsynth_popm_s1_u8(") != std::string::npos, "stride-1 must emit out-of-line popm_s1_u8");
        require(code.find("_mm512_") == std::string::npos, "stride-1 model TU MUST contain zero _mm512_ intrinsics");
    }

    // 1b. Interleave-2: 2 selector vectors S0, S1 sharing 29x32 data columns -> 64 outputs
    {
        Design design;
        auto& g = design.createGraph("pop_interleave2");
        constexpr std::size_t K = 29;
        constexpr std::size_t H = 32;
        std::vector<ValueId> s0(K), s1(K);
        for (std::size_t r = 0; r < K; ++r) {
            s0[r] = makeVal(g, 1);
            g.bindInputPort("s0_" + std::to_string(r), s0[r]);
            s1[r] = makeVal(g, 1);
            g.bindInputPort("s1_" + std::to_string(r), s1[r]);
        }
        std::vector<ValueId> data(K * H);
        for (std::size_t r = 0; r < K; ++r) {
            for (std::size_t c = 0; c < H; ++c) {
                data[r * H + c] = makeVal(g, 1);
                g.bindInputPort("d_" + std::to_string(r) + "_" + std::to_string(c), data[r * H + c]);
            }
        }
        Schedule sched;
        sched.partitionMode = PartitionMode::Legacy;
        Node node;
        node.kind = NodeKind::Combinational;

        for (std::size_t c = 0; c < H; ++c) {
            for (int bank = 0; bank < 2; ++bank) {
                std::vector<ValueId> terms(K);
                for (std::size_t r = 0; r < K; ++r) {
                    terms[r] = makeVal(g, 1);
                    node.members.push_back(addOp(g, op::bitAnd, {bank == 0 ? s0[r] : s1[r], data[r * H + c]}, {terms[r]}));
                }
                const auto packed = makeVal(g, static_cast<int32_t>(K));
                node.members.push_back(addOp(g, sim::op::bitpack, terms, {packed}));
                const auto out = makeVal(g, 6);
                node.members.push_back(addOp(g, sim::op::popcount, {packed}, {out}));
                g.bindOutputPort("y_" + std::to_string(c * 2 + bank), out);
                sched.cones.visible.push_back(out);
            }
        }
        sched.nodes.push_back(std::move(node));
        const auto plan = buildLocalPlan(g, sched, LocalOptions{}, 1);
        require(plan.stats.maskedPopMatrices == 1, "P3E.1 interleave-2 expected 1 matrix");
        require(plan.stats.maskedPopMatrixOutputs == 2 * H, "P3E.1 interleave-2 expected 64 outputs");
        const auto& pm = plan.nodes[0].maskedPopMatrices[0];
        require(pm.interleave2 && pm.numTerms == K && pm.numOutputs == 2 * H, "interleave-2 metadata");

        // Emit and compile-run BOTH stride-1 partial tail (M=17) and interleave-2 partial tail (M=18)
        // right up against a PROT_NONE guard page!
        LocalMaskedPopMatrix pmS1;
        pmS1.numTerms = 19;
        pmS1.numOutputs = 17;
        pmS1.interleave2 = false;
        std::vector<std::string> ps0(19), ps1, pde(19 * 17);
        for (std::size_t r = 0; r < 19; ++r) {
            ps0[r] = "sel0[" + std::to_string(r) + "]";
            for (std::size_t c = 0; c < 17; ++c)
                pde[r * 17 + c] = "rowPtr[" + std::to_string(r) + "][" + std::to_string(c) + "]";
        }
        const auto codeS1 = emitMaskedPopMatrix(1, pmS1, ps0, ps1, pde);

        LocalMaskedPopMatrix pmI2;
        pmI2.numTerms = 19;
        pmI2.numOutputs = 18;
        pmI2.interleave2 = true;
        std::vector<std::string> is0(19), is1(19), ide(19 * 9);
        for (std::size_t r = 0; r < 19; ++r) {
            is0[r] = "sel0[" + std::to_string(r) + "]";
            is1[r] = "sel1[" + std::to_string(r) + "]";
            for (std::size_t c = 0; c < 9; ++c)
                ide[r * 9 + c] = "rowPtr[" + std::to_string(r) + "][" + std::to_string(c) + "]";
        }
        const auto codeI2 = emitMaskedPopMatrix(2, pmI2, is0, is1, ide);
        require(codeI2.find("grh_progsynth_popm_i2_u8(") != std::string::npos, "interleave-2 must emit out-of-line popm_i2_u8");
        require(codeI2.find("_mm512_") == std::string::npos, "interleave-2 model TU MUST contain zero _mm512_ intrinsics");

        std::ostringstream cpp;
        cpp << "int main() {\n"
            << "    const std::size_t pg = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));\n"
            << "    auto* mem = static_cast<std::uint8_t*>(mmap(nullptr, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));\n"
            << "    if (mem == MAP_FAILED) return 2;\n"
            << "    if (mprotect(mem + pg, pg, PROT_NONE) != 0) return 3;\n"
            << "    std::uint64_t rng = 0x123456789ABCDEFULL;\n"
            << "    auto nextByte = [&]() -> std::uint8_t { rng = rng * 6364136223846793005ULL + 1442695040888963407ULL; return static_cast<std::uint8_t>(rng >> 56); };\n"
            << "    for (int iter = 0; iter < 500; ++iter) {\n"
            << "        std::uint8_t sel0[19], sel1[19];\n"
            << "        std::uint8_t* rowPtr[19];\n"
            << "        // Place row 18 RIGHT against the PROT_NONE page boundary (17 bytes before fault)!\n"
            << "        for (int r = 0; r < 19; ++r) {\n"
            << "            sel0[r] = nextByte();\n"
            << "            sel1[r] = nextByte();\n"
            << "            rowPtr[r] = mem + pg - 17 - (18 - r) * 17;\n"
            << "            for (int c = 0; c < 17; ++c) rowPtr[r][c] = nextByte();\n"
            << "        }\n"
            << "        {\n" << codeS1 << "\n"
            << "            for (int c = 0; c < 17; ++c) {\n"
            << "                std::uint8_t ref = 0;\n"
            << "                for (int r = 0; r < 19; ++r) ref += static_cast<std::uint8_t>((sel0[r] & 1U) & (rowPtr[r][c] & 1U));\n"
            << "                if (grh_ps_popm_1[c] != ref) return 10;\n"
            << "            }\n"
            << "        }\n"
            << "        // Now test Interleave-2 right against PROT_NONE page boundary (9 bytes before fault)!\n"
            << "        for (int r = 0; r < 19; ++r) {\n"
            << "            rowPtr[r] = mem + pg - 9 - (18 - r) * 9;\n"
            << "            for (int c = 0; c < 9; ++c) rowPtr[r][c] = nextByte();\n"
            << "        }\n"
            << "        {\n" << codeI2 << "\n"
            << "            for (int c = 0; c < 9; ++c) {\n"
            << "                std::uint8_t ref0 = 0, ref1 = 0;\n"
            << "                for (int r = 0; r < 19; ++r) {\n"
            << "                    ref0 += static_cast<std::uint8_t>((sel0[r] & 1U) & (rowPtr[r][c] & 1U));\n"
            << "                    ref1 += static_cast<std::uint8_t>((sel1[r] & 1U) & (rowPtr[r][c] & 1U));\n"
            << "                }\n"
            << "                if (grh_ps_popm_2[c * 2] != ref0 || grh_ps_popm_2[c * 2 + 1] != ref1) return 11;\n"
            << "            }\n"
            << "        }\n"
            << "    }\n"
            << "    munmap(mem, 2 * pg);\n"
            << "    return 0;\n"
            << "}\n";
        compileAndRunCpp("test_p3e1_popm", cpp.str());
    }
    std::cout << "PASS: testP3E1MaskedPopMatrix\n";
}

// =============================================================================
// Test 2: P3E.2 SharedHistogram (real 1329 affine + u16 monotonic w/ duplicate
//         empty bins + ALL 3 Astra soundness traps + 4 negative rejections!)
// =============================================================================
void testP3E2SharedHistogram() {
    // Build exact `compute_shared_mask_1329`-style body (7-bin, sticky rearm, clear, reset, inhibit, gate).
    const std::string hist1329Body = R"CPP(
if ((grh_storage_0[1] != 0) | (grh_storage_0[static_cast<std::size_t>(p.f1)] != 0) | (grh_storage_0[148795] != 0)) {
Sync::orByte(active_[static_cast<std::size_t>(p.f3)], static_cast<std::uint32_t>(p.f4));
std::uint8_t grh_v0{};
const auto grh_v42 = grh_storage_1[static_cast<std::size_t>(p.f5)];
grh_v0 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v42) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f6))));
grh_v1 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v42) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f7))));
grh_v2 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v1)));
const auto grh_v43 = grh_storage_0[static_cast<std::size_t>(p.f1)];
grh_v3 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v43) & static_cast<std::uint32_t>(grh_v2)));
grh_v4 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v42) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f7))));
grh_v5 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v42) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f10))));
grh_v6 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v4) & static_cast<std::uint32_t>(grh_v5)));
grh_v7 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v43) & static_cast<std::uint32_t>(grh_v6)));
grh_v8 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v42) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f10))));
grh_v9 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v42) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f12))));
grh_v10 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v8) & static_cast<std::uint32_t>(grh_v9)));
grh_v11 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v43) & static_cast<std::uint32_t>(grh_v10)));
grh_v12 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v42) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f12))));
grh_v13 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v42) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f14))));
grh_v14 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v12) & static_cast<std::uint32_t>(grh_v13)));
grh_v15 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v43) & static_cast<std::uint32_t>(grh_v14)));
const bool grh_v44 = (grh_storage_0[2] != 0);
grh_v28 = static_cast<std::uint8_t>((!grh_v44 & grh_v3));
const auto grh_v45 = grh_storage_0[148794];
grh_v29 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v28) & static_cast<std::uint32_t>(grh_v45)));
grh_v30 = static_cast<std::uint8_t>((!grh_v44 & grh_v7));
grh_v31 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v30) & static_cast<std::uint32_t>(grh_v45)));
grh_v32 = static_cast<std::uint8_t>((!grh_v44 & grh_v11));
grh_v33 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v32) & static_cast<std::uint32_t>(grh_v45)));
grh_v34 = static_cast<std::uint8_t>((!grh_v44 & grh_v15));
grh_v35 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v34) & static_cast<std::uint32_t>(grh_v45)));
std::uint64_t grh_v46 = grh_state_6[static_cast<std::size_t>(p.f23)];
std::uint64_t grh_v47 = grh_state_6[static_cast<std::size_t>(p.f23) + 1U];
std::uint64_t grh_v48 = grh_state_6[static_cast<std::size_t>(p.f23) + 2U];
std::uint64_t grh_v49 = grh_state_6[static_cast<std::size_t>(p.f23) + 3U];
if ((grh_storage_0[148795] != 0)) {
{
grh_v46 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_v47 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_v48 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_v49 = static_cast<std::uint64_t>(0x0ULL);
}
}
{
std::uint64_t grh_v53{};
grh_v53 = static_cast<std::uint64_t>(grh_state_6[static_cast<std::size_t>(p.f23)]);
std::uint64_t grh_v54{};
grh_v54 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v53) + static_cast<std::uint64_t>(grh_storage_1[2812])));
const bool grh_en = static_cast<bool>((grh_v29 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v54));
grh_v46 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v46);
}
{
std::uint64_t grh_v55{};
grh_v55 = static_cast<std::uint64_t>(grh_state_6[static_cast<std::size_t>(p.f23) + 1U]);
std::uint64_t grh_v56{};
grh_v56 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v55) + static_cast<std::uint64_t>(grh_storage_1[2812])));
const bool grh_en = static_cast<bool>((grh_v31 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v56));
grh_v47 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v47);
}
{
std::uint64_t grh_v57{};
grh_v57 = static_cast<std::uint64_t>(grh_state_6[static_cast<std::size_t>(p.f23) + 2U]);
std::uint64_t grh_v58{};
grh_v58 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v57) + static_cast<std::uint64_t>(grh_storage_1[2812])));
const bool grh_en = static_cast<bool>((grh_v33 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v58));
grh_v48 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v48);
}
{
std::uint64_t grh_v59{};
grh_v59 = static_cast<std::uint64_t>(grh_state_6[static_cast<std::size_t>(p.f23) + 3U]);
std::uint64_t grh_v60{};
grh_v60 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v59) + static_cast<std::uint64_t>(grh_storage_1[2812])));
const bool grh_en = static_cast<bool>((grh_v35 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v60));
grh_v49 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v49);
}
if ((grh_storage_0[1] != 0)) {
{
grh_v46 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_v47 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_v48 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_v49 = static_cast<std::uint64_t>(0x0ULL);
}
}
grh_state_6[static_cast<std::size_t>(p.f23)] = grh_v46;
grh_state_6[static_cast<std::size_t>(p.f23) + 1U] = grh_v47;
grh_state_6[static_cast<std::size_t>(p.f23) + 2U] = grh_v48;
grh_state_6[static_cast<std::size_t>(p.f23) + 3U] = grh_v49;
}
)CPP";

    const std::string decl = R"CPP(
struct SharedParams_1329 {
    std::uint32_t f1;
    std::uint32_t f3;
    std::uint32_t f4;
    std::uint32_t f5;
    std::uint32_t f6;
    std::uint32_t f7;
    std::uint32_t f10;
    std::uint32_t f12;
    std::uint32_t f14;
    std::uint32_t f23;
};
)CPP";

    // 2a. Strictly positive affine rows (strides 1, 5, 50, 200) -> affine specialization!
    const std::string affineTable = R"CPP(
const SharedParams_1329 kSharedParams_1329[3] = {
    {3, 0, 1, 0, 10, 11, 12, 13, 14, 0},
    {3, 0, 1, 0, 100, 150, 200, 250, 300, 0},
    {3, 0, 1, 0, 0, 200, 400, 600, 800, 0},
};
)CPP";
    const auto affSpec = trySpecializeSharedHistogram(hist1329Body, decl, affineTable);
    require(affSpec.has_value(), "P3E.2 affine histogram must specialize");
    require(affSpec->find("grh_progsynth_hist_bin_affine") != std::string::npos, "expected affine helper");
    require(affSpec->find("Sync::orByte(active_[static_cast<std::size_t>(p.f3)], static_cast<std::uint32_t>(p.f4));") != std::string::npos,
            "sticky rearm MUST be preserved verbatim");
    require(affSpec->find("continue") == std::string::npos && affSpec->find("return") == std::string::npos,
            "zero continue/return inside specialized histogram");

    // 2b. Monotonic u16 with duplicate empty bin `[10, 10)` -> u16 AVX-512 specialization!
    const std::string monoTable = R"CPP(
const SharedParams_1329 kSharedParams_1329[2] = {
    {3, 0, 1, 0, 5, 10, 10, 25, 100, 0},
    {3, 0, 1, 0, 0, 1, 100, 1000, 65535, 0},
};
)CPP";
    const auto monoSpec = trySpecializeSharedHistogram(hist1329Body, decl, monoTable);
    require(monoSpec.has_value(), "P3E.2 monotonic u16 histogram with empty bin must specialize");
    require(monoSpec->find("grh_progsynth_hist_bin_monotonic_u16") != std::string::npos, "expected monotonic_u16 helper");

    // 2c. Negative tests (Astra mandatory rejections!):
    //   - Non-monotonic row (e1=20 > e2=15) -> REJECT!
    const std::string nonMonoTable = R"CPP(
const SharedParams_1329 kSharedParams_1329[1] = {
    {3, 0, 1, 0, 5, 20, 15, 25, 100, 0},
};
)CPP";
    require(!trySpecializeSharedHistogram(hist1329Body, decl, nonMonoTable).has_value(),
            "non-monotonic endpoints MUST be rejected");

    //   - Non-affine row with eLast > 65535 -> REJECT!
    const std::string overflowU16Table = R"CPP(
const SharedParams_1329 kSharedParams_1329[1] = {
    {3, 0, 1, 0, 0, 10, 50, 100, 70000, 0},
};
)CPP";
    require(!trySpecializeSharedHistogram(hist1329Body, decl, overflowU16Table).has_value(),
            "non-affine >65535 endpoint MUST be rejected");

    //   - Extra side effect inside body -> REJECT!
    std::string badSideEffect = hist1329Body;
    badSideEffect.insert(badSideEffect.rfind('}'), "grh_state_6[99] = 1ULL;\n");
    require(!trySpecializeSharedHistogram(badSideEffect, decl, affineTable).has_value(),
            "extra state write MUST be rejected");

    // 2d. Compiled exhaustive transition-table proof across ALL 32 control combinations
    //     x edge/overflow/UINT64_MAX inputs x wraparound counters x sticky rearm!
    std::ostringstream cpp;
    cpp << decl << "\n"
        << "struct Sync { static void orByte(std::uint8_t& b, std::uint32_t m) { b |= static_cast<std::uint8_t>(m); } };\n"
        << "struct Harness {\n"
        << "    std::uint8_t active_[8]{};\n"
        << "    std::uint8_t grh_storage_0[148800]{};\n"
        << "    std::uint64_t grh_storage_1[3000]{};\n"
        << "    std::uint64_t grh_state_6[8]{};\n"
        << "    void runRef(const SharedParams_1329& p) {\n"
        << "        std::uint8_t grh_v1{},grh_v2{},grh_v3{},grh_v4{},grh_v5{},grh_v6{},grh_v7{},grh_v8{},grh_v9{},grh_v10{},grh_v11{},grh_v12{},grh_v13{},grh_v14{},grh_v15{};\n"
        << "        std::uint8_t grh_v28{},grh_v29{},grh_v30{},grh_v31{},grh_v32{},grh_v33{},grh_v34{},grh_v35{};\n"
        << hist1329Body << "\n    }\n"
        << "    void runAff(const SharedParams_1329& p) {\n" << *affSpec << "\n    }\n"
        << "    void runMono(const SharedParams_1329& p) {\n" << *monoSpec << "\n    }\n"
        << "};\n"
        << "int main() {\n"
        << "    const SharedParams_1329 affRows[3] = {\n"
        << "        {3, 0, 1, 0, 10, 11, 12, 13, 14, 0},\n"
        << "        {3, 0, 1, 0, 100, 150, 200, 250, 300, 0},\n"
        << "        {3, 0, 1, 0, 0, 200, 400, 600, 800, 0},\n"
        << "    };\n"
        << "    const SharedParams_1329 monoRows[2] = {\n"
        << "        {3, 0, 1, 0, 5, 10, 10, 25, 100, 0},\n"
        << "        {3, 0, 1, 0, 0, 1, 100, 1000, 65535, 0},\n"
        << "    };\n"
        << "    const std::uint64_t xs[] = {0, 1, 4, 5, 9, 10, 11, 12, 13, 14, 24, 25, 99, 100, 150, 199, 200, 299, 300, 799, 800, 65534, 65535, 65536, 0x10005ULL, ~0ULL};\n"
        << "    auto check = [&](const SharedParams_1329& p, bool isAff) {\n"
        << "        for (int mask = 0; mask < 32; ++mask) {\n"
        << "            for (std::uint64_t x : xs) {\n"
        << "                Harness a{}, b{};\n"
        << "                for (int k = 0; k < 4; ++k) a.grh_state_6[k] = b.grh_state_6[k] = (~0ULL) - 2ULL + k;\n"
        << "                a.grh_storage_0[1] = b.grh_storage_0[1] = (mask >> 0) & 1;       // reset\n"
        << "                a.grh_storage_0[148795] = b.grh_storage_0[148795] = (mask >> 1) & 1; // clear\n"
        << "                a.grh_storage_0[3] = b.grh_storage_0[3] = (mask >> 2) & 1;       // en\n"
        << "                a.grh_storage_0[2] = b.grh_storage_0[2] = (mask >> 3) & 1;       // inhibit\n"
        << "                a.grh_storage_0[148794] = b.grh_storage_0[148794] = (mask >> 4) & 1; // gate\n"
        << "                a.grh_storage_1[0] = b.grh_storage_1[0] = x;\n"
        << "                a.grh_storage_1[2812] = b.grh_storage_1[2812] = 5ULL;            // wraparound!\n"
        << "                a.runRef(p);\n"
        << "                if (isAff) b.runAff(p); else b.runMono(p);\n"
        << "                if (a.active_[0] != b.active_[0]) return 1;\n"
        << "                for (int k = 0; k < 4; ++k) if (a.grh_state_6[k] != b.grh_state_6[k]) return 2;\n"
        << "            }\n"
        << "        }\n"
        << "        return 0;\n"
        << "    };\n"
        << "    for (const auto& r : affRows) if (int rc = check(r, true)) return 20 + rc;\n"
        << "    for (const auto& r : monoRows) if (int rc = check(r, false)) return 30 + rc;\n"
        << "    return 0;\n"
        << "}\n";
    compileAndRunCpp("test_p3e2_hist", cpp.str());
    std::cout << "PASS: testP3E2SharedHistogram\n";
}

// =============================================================================
// Test 3: P3E.3 DecodeDictionary (3 identical 10-family DecodeUnits, 120 rows,
//         nibble-packed shared dict + exhaustive proof + negative checks)
// =============================================================================
void testP3E3DecodeDictionary() {
    Design design;
    auto& g = design.createGraph("decode_dict_test");
    Schedule sched;
    sched.partitionMode = PartitionMode::EventTwoLayer;

    // 10 families x 12 rows = 120 rows across 3 identical DecodeUnit nodes, supportMask = 0x0003C07F (11 bits)
    const std::uint32_t masks[10] = {
        0x0000007FU, 0x0000307FU, 0x0000707FU, 0x0000C07FU, 0x0001C07FU,
        0x0002C07FU, 0x0003C07FU, 0x0000007FU, 0x0000707FU, 0x0003C07FU,
    };

    std::vector<std::vector<std::uint32_t>> famConsts(10);
    for (int f = 0; f < 10; ++f) {
        for (int r = 0; r < 12; ++r) {
            // Distinct valid constants strictly within masks[f].
            const std::uint32_t c = ((static_cast<std::uint32_t>(r) * 0x1105U + static_cast<std::uint32_t>(f) * 3U) & masks[f]);
            if (std::find(famConsts[f].begin(), famConsts[f].end(), c) == famConsts[f].end())
                famConsts[f].push_back(c);
            else {
                // Guarantee 12 distinct constants.
                std::uint32_t alt = r;
                while (std::find(famConsts[f].begin(), famConsts[f].end(), alt & masks[f]) != famConsts[f].end())
                    ++alt;
                famConsts[f].push_back(alt & masks[f]);
            }
        }
    }

    for (int inst = 0; inst < 3; ++inst) {
        Node node;
        node.kind = NodeKind::Combinational;
        const auto baseIn = makeVal(g, 32);
        g.bindInputPort("instr_" + std::to_string(inst), baseIn);
        for (int f = 0; f < 10; ++f) {
            const auto maskVal = makeConst(g, 32, "32'h" + ([&]() {
                char buf[16];
                std::snprintf(buf, sizeof(buf), "%x", masks[f]);
                return std::string(buf);
            })(), &node.members);
            const auto maskedIn = makeVal(g, 32);
            node.members.push_back(addOp(g, op::bitAnd, {baseIn, maskVal}, {maskedIn}));

            DecodeFamily df;
            df.input = maskedIn;
            for (const auto c : famConsts[f]) {
                const auto cVal = makeConst(g, 32, std::to_string(c), &node.members);
                const auto res = makeVal(g, 1);
                const auto eqOp = addOp(g, op::eq, {maskedIn, cVal}, {res});
                node.members.push_back(eqOp);
                df.rows.push_back({c, eqOp, res});
            }
            const std::size_t fid = sched.decodeFamilies.size();
            sched.decodeFamilies.push_back(std::move(df));
            node.decodeFamilies.push_back(fid);
        }
        sched.nodes.push_back(std::move(node));
    }

    const auto plan = buildDecodeDictionaries(g, sched);
    require(plan.dicts.size() == 1, "P3E.3 expected 1 shared dictionary across 3 instances");
    require(plan.bindings.size() == 30, "P3E.3 expected all 30 families bound");
    require(plan.dicts[0].nibblePacked, "max 12 rows should be nibble-packed");
    require(plan.totalRodataBytes() <= 16384, "dict must be <= 16 KiB");

    const auto decls = plan.emitDeclarations();
    const auto defs = plan.emitDefinitions();
    const auto lookup0 = plan.emitLookup(0, "x");
    require(lookup0.has_value() && lookup0->find("kGrhProgsynthDecodeDict_0.lookup") != std::string::npos,
            "P3E.3 lookup emission");

    // Compile emitted dict + verify bit-exactness including random high bits OUTSIDE supportMask!
    std::ostringstream cpp;
    cpp << decls << "\n" << defs << "\n"
        << "int main() {\n"
        << "    const std::uint32_t masks[10] = {0x7FU,0x307FU,0x707FU,0xC07FU,0x1C07FU,0x2C07FU,0x3C07FU,0x7FU,0x707FU,0x3C07FU};\n"
        << "    const std::uint32_t consts[10][12] = {\n";
    for (int f = 0; f < 10; ++f) {
        cpp << "        {";
        for (int r = 0; r < 12; ++r) {
            if (r) cpp << ",";
            cpp << famConsts[f][r] << "U";
        }
        cpp << "},\n";
    }
    cpp << "    };\n"
        << "    // Map canonical sorted slot back to original family index via binding lookup.\n"
        << "    std::uint32_t rng = 0xCAFEBABEU;\n"
        << "    for (int t = 0; t < 50000; ++t) {\n"
        << "        rng = rng * 1664525U + 1013904223U;\n"
        << "        const std::uint32_t x = rng;\n";
    for (int f = 0; f < 10; ++f) {
        const auto lk = plan.emitLookup(static_cast<std::size_t>(f), "x");
        require(lk.has_value(), "binding missing");
        cpp << "        {\n"
            << "            " << *lk
            << "            std::size_t ref = 0;\n"
            << "            const std::uint32_t m = x & masks[" << f << "];\n"
            << "            for (int r = 0; r < 12; ++r) if (consts[" << f << "][r] == m) { ref = r + 1; break; }\n"
            << "            if (selected != ref) return " << (40 + f) << ";\n"
            << "        }\n";
    }
    cpp << "    }\n    return 0;\n}\n";
    compileAndRunCpp("test_p3e3_dict", cpp.str());

    // Negative check: only 2 instances -> MUST reject under default minInstances=3!
    sched.nodes.pop_back();
    const auto plan2 = buildDecodeDictionaries(g, sched);
    require(plan2.empty(), "fewer than 3 matching instances MUST not emit shared dict");
    std::cout << "PASS: testP3E3DecodeDictionary\n";
}

// =============================================================================
// Test 4: P3E.4 SegmentLocalReductionTile (288 discrete mux + 64-arm oneHotMux
//         + residual + stride -1 + compiled AVX-512 PROT_NONE execution)
// =============================================================================
void testP3E4SegmentReductionTile() {
    Design design;
    auto& g = design.createGraph("seg_tile_test");
    constexpr std::size_t N = 288;
    constexpr std::size_t P = 64;

    std::vector<ValueId> sels(N), datas(N), pDatas(P);
    for (std::size_t i = 0; i < N; ++i) {
        sels[i] = makeVal(g, 1);
        g.bindInputPort("s_" + std::to_string(i), sels[i]);
        datas[i] = makeVal(g, 8);
        g.bindInputPort("d_" + std::to_string(i), datas[i]);
    }
    const auto pMask = makeVal(g, 64);
    g.bindInputPort("pmask", pMask);
    for (std::size_t i = 0; i < P; ++i) {
        pDatas[i] = makeVal(g, 8);
        g.bindInputPort("pd_" + std::to_string(i), pDatas[i]);
    }
    const auto extraRes = makeVal(g, 8);
    g.bindInputPort("extra", extraRes);

    Schedule sched;
    sched.partitionMode = PartitionMode::Legacy;
    Node node;
    node.kind = NodeKind::Combinational;

    const auto zero8 = makeConst(g, 8, "8'd0", &node.members);
    std::vector<ValueId> ohArgs;
    ohArgs.push_back(pMask);
    ohArgs.insert(ohArgs.end(), pDatas.begin(), pDatas.end());
    const auto ohOut = makeVal(g, 8);
    node.members.push_back(addOp(g, sim::op::oneHotMux, ohArgs, {ohOut}));

    // Linear 288-term OR chain starting from `bitOr(extraRes, ohOut)` (exact 58186 shape!).
    ValueId acc = makeVal(g, 8);
    node.members.push_back(addOp(g, op::bitOr, {extraRes, ohOut}, {acc}));
    for (std::size_t i = 0; i < N; ++i) {
        const auto mOut = makeVal(g, 8);
        node.members.push_back(addOp(g, op::mux, {sels[i], datas[i], zero8}, {mOut}));
        const auto nextAcc = makeVal(g, 8);
        node.members.push_back(addOp(g, op::bitOr, {acc, mOut}, {nextAcc}));
        acc = nextAcc;
    }
    g.bindOutputPort("y", acc);
    sched.cones.visible.push_back(acc);
    sched.nodes.push_back(std::move(node));

    const auto plan = buildLocalPlan(g, sched, LocalOptions{}, 1);
    require(plan.stats.reductionTiles == 1, "P3E.4 expected 1 reduction tile");
    require(plan.stats.reductionTileTerms == N, "P3E.4 expected 288 discrete terms");
    const auto& rt = plan.nodes[0].reductionTiles[0];
    require(rt.packedTiles.size() == 1 && rt.packedTiles[0].dataVals.size() == P, "P3E.4 expected 64-arm packed tile");
    require(rt.residuals.size() == 1, "P3E.4 expected 1 residual");

    // Emit C++ with contiguous pool expressions & verify AVX-512 helper calls!
    std::vector<std::string> se(N), de(N), pme{"pmask"}, re{"extra"};
    for (std::size_t i = 0; i < N; ++i) {
        se[i] = "sels[" + std::to_string(i) + "]";
        de[i] = "datas[" + std::to_string(i) + "]";
    }
    std::vector<std::vector<std::string>> pde(1);
    for (std::size_t i = 0; i < P; ++i) pde[0].push_back("pdatas[" + std::to_string(i) + "]");

    const auto expr = emitLocalReductionTile(rt, se, de, pme, pde, re);
    require(expr.find("grh_progsynth_seg_tile_or_u8(&sels[0], &datas[0], 288U, false)") != std::string::npos,
            "P3E.4 must emit 288-byte AVX-512 seg_tile_or_u8");
    require(expr.find("grh_progsynth_seg_tile_mask64_or_u8(static_cast<std::uint64_t>(pmask), &pdatas[0], 64U)") != std::string::npos,
            "P3E.4 must emit 64-arm AVX-512 seg_tile_mask64_or_u8");

    // Test stride -1 descending run too!
    std::vector<std::string> seRev(N), deRev(N);
    for (std::size_t i = 0; i < N; ++i) {
        seRev[i] = "sels[" + std::to_string(N - 1 - i) + "]";
        deRev[i] = "datas[" + std::to_string(N - 1 - i) + "]";
    }
    const auto exprRev = emitLocalReductionTile(rt, seRev, deRev, pme, pde, re);
    require(exprRev.find("grh_progsynth_seg_tile_or_u8(&sels[0], &datas[0], 288U, false)") != std::string::npos,
            "P3E.4 must handle descending stride -1 runs");

    // Compile and run AVX-512 + PROT_NONE guard-page proof across tricky tail sizes!
    std::ostringstream cpp;
    cpp << "int main() {\n"
        << "    const std::size_t pg = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));\n"
        << "    auto* memS = static_cast<std::uint8_t*>(mmap(nullptr, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));\n"
        << "    auto* memD = static_cast<std::uint8_t*>(mmap(nullptr, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));\n"
        << "    if (memS == MAP_FAILED || memD == MAP_FAILED) return 2;\n"
        << "    if (mprotect(memS + pg, pg, PROT_NONE) != 0 || mprotect(memD + pg, pg, PROT_NONE) != 0) return 3;\n"
        << "    std::uint64_t rng = 0xDEADBEEF12345678ULL;\n"
        << "    auto nextU64 = [&]() { rng = rng * 6364136223846793005ULL + 1442695040888963407ULL; return rng; };\n"
        << "    const std::size_t lens[] = {16, 17, 63, 64, 65, 127, 128, 129, 288};\n"
        << "    for (std::size_t n : lens) {\n"
        << "        auto* sPtr = memS + pg - n;\n"
        << "        auto* dPtr = memD + pg - n;\n"
        << "        for (int iter = 0; iter < 200; ++iter) {\n"
        << "            for (std::size_t k = 0; k < n; ++k) {\n"
        << "                sPtr[k] = static_cast<std::uint8_t>(nextU64() >> 56);\n"
        << "                dPtr[k] = static_cast<std::uint8_t>(nextU64() >> 56);\n"
        << "            }\n"
        << "            for (bool inv : {false, true}) {\n"
        << "                std::uint8_t ref = 0;\n"
        << "                for (std::size_t k = 0; k < n; ++k) {\n"
        << "                    const bool en = ((sPtr[k] & 1U) != 0U) ^ inv;\n"
        << "                    if (en) ref |= dPtr[k];\n"
        << "                }\n"
        << "                const std::uint8_t got = grh_progsynth_seg_tile_or_u8(sPtr, dPtr, n, inv);\n"
        << "                if (got != ref) return 50;\n"
        << "            }\n"
        << "        }\n"
        << "    }\n"
        << "    const std::size_t mlens[] = {16, 33, 64};\n"
        << "    for (std::size_t n : mlens) {\n"
        << "        auto* dPtr = memD + pg - n;\n"
        << "        for (int iter = 0; iter < 300; ++iter) {\n"
        << "            for (std::size_t k = 0; k < n; ++k) dPtr[k] = static_cast<std::uint8_t>(nextU64() >> 56);\n"
        << "            std::uint64_t m = (iter == 0) ? 0ULL : (iter <= 64 ? (1ULL << (iter % n)) : nextU64());\n"
        << "            std::uint8_t ref = 0;\n"
        << "            for (std::size_t k = 0; k < n; ++k) if ((m >> k) & 1ULL) ref |= dPtr[k];\n"
        << "            if (grh_progsynth_seg_tile_mask64_or_u8(m, dPtr, n) != ref) return 51;\n"
        << "        }\n"
        << "    }\n"
        << "    munmap(memS, 2 * pg); munmap(memD, 2 * pg);\n"
        << "    return 0;\n"
        << "}\n";
    compileAndRunCpp("test_p3e4_segtile", cpp.str());
    std::cout << "PASS: testP3E4SegmentReductionTile\n";
}

} // namespace

int main() {
    testP3E1MaskedPopMatrix();
    testP3E2SharedHistogram();
    testP3E3DecodeDictionary();
    testP3E4SegmentReductionTile();
    std::cout << "ALL P3E TESTS PASSED!\n";
    return 0;
}
