#include "transform/grhsim-emit/skeleton.hpp"
#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::transform::progsynth;

namespace {

std::string findCompiler() {
#ifdef WOLVRIX_CXX
    if (std::filesystem::exists(WOLVRIX_CXX))
        return WOLVRIX_CXX;
#endif
    return "c++";
}

std::filesystem::path getTmpDir() {
    std::filesystem::path base =
        std::getenv("TMPDIR") ? std::filesystem::path(std::getenv("TMPDIR"))
                              : std::filesystem::temp_directory_path();
    std::filesystem::path dir = base / "grhsim_progsynth_p13_test_tmp";
    std::filesystem::create_directories(dir);
    return dir;
}

void writeText(const std::filesystem::path& p, const std::string& content) {
    std::ofstream out(p, std::ios::binary);
    assert(out.good());
    out << content;
    out.close();
    assert(out.good());
}

std::string joinFn(const emit::ModelFunction& fn) {
    std::ostringstream ss;
    for (const auto& st : fn.statements) ss << st.code;
    return ss.str();
}

// =============================================================================
// 1. P13E-1 Pack72: Positive + Negative (Duplicate local source & Mixed frame prefix)
// =============================================================================
void testPack72NegativeGuards() {
    auto makeRec72 = [](const std::string& dst, int k) {
        std::ostringstream s;
        s << "{\nunsigned _BitInt(72) grh_c_assembly_" << k << " = 0;\n"
          << "if constexpr (std::endian::native == std::endian::little) {\n"
          << "auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&grh_c_assembly_" << k << ");\n"
          << "grh_bp[0] = static_cast<std::uint8_t>(a_" << k << ");\n"
          << "{ const std::uint32_t grh_v = static_cast<std::uint32_t>(b_" << k << "); std::memcpy(grh_bp + 1, &grh_v, 4); }\n"
          << "{ const std::uint32_t grh_v = static_cast<std::uint32_t>(c_" << k << "); std::memcpy(grh_bp + 5, &grh_v, 4); }\n"
          << "} else {}\n"
          << dst << " = static_cast<unsigned _BitInt(72)>(grh_c_assembly_" << k << ");\n}\n";
        return s.str();
    };

    // Case A: Duplicate local source record in concatenation -> MUST REJECT (Astra P0 #1)
    {
        emit::ModelFunction fn;
        fn.name = "compute_node_7201";
        fn.statements.emplace_back("unsigned _BitInt(72) r0{};\nunsigned _BitInt(1152) big{};\n", nullptr);
        fn.statements.emplace_back(makeRec72("r0", 0), nullptr);
        std::ostringstream asmBig;
        asmBig << "{\nunsigned _BitInt(1152) grh_c_assembly_99 = 0;\n"
               << "if constexpr (std::endian::native == std::endian::little) {\n"
               << "auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&grh_c_assembly_99);\n";
        for (int k = 0; k < 16; ++k) {
            std::string src = (k == 0 || k == 3) ? "r0" : ("frame.grh_locals_1[" + std::to_string(k) + "]");
            asmBig << "{ const unsigned _BitInt(72) grh_v = static_cast<unsigned _BitInt(72)>(" << src
                   << "); std::memcpy(grh_bp + " << (k * 9) << ", &grh_v, 9); }\n";
        }
        asmBig << "} else {}\nbig = static_cast<unsigned _BitInt(1152)>(grh_c_assembly_99);\n}\n";
        fn.statements.emplace_back(asmBig.str(), nullptr);
        fn.statements.emplace_back(
            "{\nstd::array<std::uint32_t, 36> arg_1{};\ngrh_runtime::dpiPack<1152>(big, arg_1);\n"
            "v_dpic_test(arg_1.data());\n}\n", nullptr);
        std::vector<emit::ModelFunction> fns{fn};
        const auto st = optimizeNodeFunctions(fns);
        assert(st.p13Pack72Tables == 0 && "Duplicate local Pack72 source must be rejected");
    }

    // Case B: Mixed frame.grh_locals_1 and frame.grh_locals_2 -> MUST REJECT (Astra P0 #2)
    {
        emit::ModelFunction fn;
        fn.name = "compute_node_7202";
        fn.statements.emplace_back("unsigned _BitInt(1152) big{};\n", nullptr);
        std::ostringstream asmBig;
        asmBig << "{\nunsigned _BitInt(1152) grh_c_assembly_99 = 0;\n"
               << "if constexpr (std::endian::native == std::endian::little) {\n"
               << "auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&grh_c_assembly_99);\n";
        for (int k = 0; k < 16; ++k) {
            std::string src = (k < 8)
                ? ("frame.grh_locals_1[" + std::to_string(k) + "]")
                : ("frame.grh_locals_2[" + std::to_string(k) + "]");
            asmBig << "{ const unsigned _BitInt(72) grh_v = static_cast<unsigned _BitInt(72)>(" << src
                   << "); std::memcpy(grh_bp + " << (k * 9) << ", &grh_v, 9); }\n";
        }
        asmBig << "} else {}\nbig = static_cast<unsigned _BitInt(1152)>(grh_c_assembly_99);\n}\n";
        fn.statements.emplace_back(asmBig.str(), nullptr);
        fn.statements.emplace_back(
            "{\nstd::array<std::uint32_t, 36> arg_1{};\ngrh_runtime::dpiPack<1152>(big, arg_1);\n"
            "v_dpic_test(arg_1.data());\n}\n", nullptr);
        std::vector<emit::ModelFunction> fns{fn};
        const auto st = optimizeNodeFunctions(fns);
        assert(st.p13Pack72Tables == 0 && "Mixed frame prefix Pack72 must be rejected");
    }
    std::cout << "[PASS] P13 Test 1: Pack72 duplicate-source & mixed-frame negative guards verified\n";
}

// =============================================================================
// 2. P13E-2 CAM Mode A (stale query write rejection) & Mode B (aliased hoist rejection)
// =============================================================================
void testCamGuardsAndPositive() {
    // Mode A negative: query loaded into `const auto q`, storage mutated BEFORE comparisons -> MUST REJECT (Astra P0 #3)
    {
        emit::ModelFunction fn;
        fn.name = "compute_node_7301";
        for (int q = 0; q < 8; ++q) {
            fn.statements.emplace_back("const auto qv_" + std::to_string(q) + " = grh_storage_0[" + std::to_string(q) + "];\n", nullptr);
        }
        fn.statements.emplace_back("grh_storage_0[0] = 99U;\n", nullptr); // Intervening write!
        for (int q = 0; q < 8; ++q) {
            for (int p = 0; p < 8; ++p) {
                fn.statements.emplace_back("std::uint8_t eq_" + std::to_string(q) + "_" + std::to_string(p) + "{};\n", nullptr);
                fn.statements.emplace_back("std::uint8_t hit_" + std::to_string(q) + "_" + std::to_string(p) + "{};\n", nullptr);
                if (p > 0) fn.statements.emplace_back("std::uint8_t or_" + std::to_string(q) + "_" + std::to_string(p) + "{};\n", nullptr);
            }
            for (int p = 0; p < 8; ++p) {
                fn.statements.emplace_back("eq_" + std::to_string(q) + "_" + std::to_string(p) +
                    " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_1[" + std::to_string(p) +
                    "]) == static_cast<std::uint32_t>(qv_" + std::to_string(q) + ")));\n", nullptr);
                fn.statements.emplace_back("hit_" + std::to_string(q) + "_" + std::to_string(p) +
                    " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_2[" + std::to_string(p) +
                    "]) & static_cast<std::uint32_t>(eq_" + std::to_string(q) + "_" + std::to_string(p) + ")));\n", nullptr);
                if (p == 1) {
                    fn.statements.emplace_back("or_" + std::to_string(q) + "_1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(hit_" +
                        std::to_string(q) + "_0) | static_cast<std::uint32_t>(hit_" + std::to_string(q) + "_1)));\n", nullptr);
                } else if (p > 1) {
                    fn.statements.emplace_back("or_" + std::to_string(q) + "_" + std::to_string(p) +
                        " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(or_" + std::to_string(q) + "_" +
                        std::to_string(p - 1) + ") | static_cast<std::uint32_t>(hit_" + std::to_string(q) + "_" +
                        std::to_string(p) + ")));\n", nullptr);
                }
            }
            fn.statements.emplace_back("out[" + std::to_string(q) + "] = or_" + std::to_string(q) + "_7;\n", nullptr);
        }
        std::vector<emit::ModelFunction> fns{fn};
        const auto st = optimizeNodeFunctions(fns);
        // Query 0 was mutated between load and compare, leaving only 7 clean queries (< 8 minimum) -> 0 groups!
        assert(st.p13CamModeAGroups == 0 && "Stale CAM Mode A query must be rejected");
    }

    // Mode B negative: hoisted `const auto` reads destination array `grh_storage_67[0]` -> MUST REJECT (Astra P0 #4)
    {
        emit::ModelFunction fn;
        fn.name = "compute_node_7302";
        for (int k = 0; k < 10; ++k) {
            fn.statements.emplace_back("std::uint8_t beq_" + std::to_string(k) + "{};\n", nullptr);
            fn.statements.emplace_back("std::uint8_t bve_" + std::to_string(k) + "{};\n", nullptr);
        }
        for (int k = 0; k < 10; ++k) {
            fn.statements.emplace_back("beq_" + std::to_string(k) +
                " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_10[" + std::to_string(k) +
                "]) == static_cast<std::uint32_t>(qtag)));\n", nullptr);
            if (k == 1) {
                // Aliased load reading destination array written by lane 0!
                fn.statements.emplace_back("const auto aliased_v = grh_storage_67[0];\n", nullptr);
            }
            std::string valTok = (k == 1) ? "aliased_v" : ("grh_storage_11[" + std::to_string(k) + "]");
            fn.statements.emplace_back("bve_" + std::to_string(k) +
                " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(en) & static_cast<std::uint32_t>(" +
                valTok + ")));\n", nullptr);
            fn.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(beq_" + std::to_string(k) +
                ") & static_cast<std::uint32_t>(bve_" + std::to_string(k) + ")));\n"
                "grh_chg_0 |= static_cast<std::uint8_t>(next != grh_storage_67[" + std::to_string(k) + "]);\n"
                "grh_storage_67[" + std::to_string(k) + "] = next;\n}\n", nullptr);
        }
        std::vector<emit::ModelFunction> fns{fn};
        const auto st = optimizeNodeFunctions(fns);
        // Lane 1 rejected -> breaks 10-lane run into [0] and [2..9] (len 8 starts at 2, lane 1 untouched!)
        const std::string code = joinFn(fns[0]);
        assert(code.find("const auto aliased_v = grh_storage_67[0];") != std::string::npos);
        // Verify aliased_v was NOT hoisted above lane 0's store to grh_storage_67[0]!
        const auto posStore0 = code.find("grh_storage_67[0] = next;");
        const auto posLoad1 = code.find("const auto aliased_v = grh_storage_67[0];");
        assert(posStore0 != std::string::npos && posLoad1 != std::string::npos && posStore0 < posLoad1);
        (void)st;
    }
    std::cout << "[PASS] P13 Test 2: CAM Mode A stale-query & Mode B alias-hoist guards verified\n";
}

// =============================================================================
// 3. P13E-4a FrameDotOr (non-bool `(x!=0)|2U` rejection + contiguous uint16_t fallback)
//    + P10 BitInt 64-bit OOB index check + compiled differential execution!
// =============================================================================
void testFrameDotOrAndBitIntCompiled() {
    // 3a. Negative test: `(x != 0) | 2U` is NOT a {0,1} boolean -> MUST REJECT (Astra P0 #5)
    {
        emit::ModelFunction fn;
        fn.name = "compute_node_7401";
        for (int k = 0; k < 8; ++k) {
            fn.statements.emplace_back("std::uint8_t c_" + std::to_string(k) + "{};\n", nullptr);
            fn.statements.emplace_back("std::uint8_t g_" + std::to_string(k) + "{};\n", nullptr);
            if (k > 0) fn.statements.emplace_back("std::uint8_t o_" + std::to_string(k) + "{};\n", nullptr);
        }
        for (int k = 0; k < 8; ++k) {
            fn.statements.emplace_back("c_" + std::to_string(k) +
                " = static_cast<std::uint8_t>(((sel[" + std::to_string(k) + "] != 0) | 2U));\n", nullptr);
            fn.statements.emplace_back("g_" + std::to_string(k) +
                " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>(c_" + std::to_string(k) +
                ")) & static_cast<std::uint32_t>(frame.grh_locals_4[" + std::to_string(k) + "])));\n", nullptr);
            if (k == 1) fn.statements.emplace_back("o_1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(g_0) | static_cast<std::uint32_t>(g_1)));\n", nullptr);
            else if (k > 1) fn.statements.emplace_back("o_" + std::to_string(k) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(o_" +
                std::to_string(k - 1) + ") | static_cast<std::uint32_t>(g_" + std::to_string(k) + ")));\n", nullptr);
        }
        fn.statements.emplace_back("out = o_7;\n", nullptr);
        std::vector<emit::ModelFunction> fns{fn};
        const auto st = optimizeNodeFunctions(fns);
        assert(st.p13FrameDotOrTrees == 0 && "Compound non-boolean `(x != 0) | 2U` must be rejected");
    }

    // 3b. Positive compiled test:
    //   - 8-term contiguous RAW AND-OR over `uint16_t` arrays (Astra P0 #6 wide-element fallback!)
    //   - 12-term bool-gated over `uint16_t` contiguous `frame.grh_locals_41` (Astra P0 #6!)
    //   - P10 BitInt dynamic extract with 64-bit OOB index `0x100000000ULL` (Astra P0 #9!)
    emit::ModelFunction fDot;
    fDot.name = "compute_node_7402";
    for (int k = 0; k < 8; ++k) {
        fDot.statements.emplace_back("std::uint8_t ra_" + std::to_string(k) + "{};\n", nullptr);
        if (k > 0) fDot.statements.emplace_back("std::uint8_t ro_" + std::to_string(k) + "{};\n", nullptr);
    }
    for (int k = 0; k < 8; ++k) {
        fDot.statements.emplace_back("ra_" + std::to_string(k) +
            " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(frame.grh_locals_40[" + std::to_string(k) +
            "]) & static_cast<std::uint32_t>(frame.grh_locals_41[" + std::to_string(k) + "])));\n", nullptr);
        if (k == 1) fDot.statements.emplace_back("ro_1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(ra_0) | static_cast<std::uint32_t>(ra_1)));\n", nullptr);
        else if (k > 1) fDot.statements.emplace_back("ro_" + std::to_string(k) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(ro_" +
            std::to_string(k - 1) + ") | static_cast<std::uint32_t>(ra_" + std::to_string(k) + ")));\n", nullptr);
    }
    fDot.statements.emplace_back("out_swar = ro_7;\n", nullptr);

    for (int k = 0; k < 12; ++k) {
        fDot.statements.emplace_back("bool cb_" + std::to_string(k) + "{};\n", nullptr);
        fDot.statements.emplace_back("std::uint8_t bg_" + std::to_string(k) + "{};\n", nullptr);
        if (k > 0) fDot.statements.emplace_back("std::uint8_t bo_" + std::to_string(k) + "{};\n", nullptr);
    }
    for (int k = 0; k < 12; ++k) {
        fDot.statements.emplace_back("cb_" + std::to_string(k) + " = (frame.grh_locals_40[" + std::to_string(k) + "] != 0);\n", nullptr);
        fDot.statements.emplace_back("bg_" + std::to_string(k) +
            " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>(cb_" + std::to_string(k) +
            ")) & static_cast<std::uint32_t>(frame.grh_locals_41[" + std::to_string(k) + "])));\n", nullptr);
        if (k == 1) fDot.statements.emplace_back("bo_1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(bg_0) | static_cast<std::uint32_t>(bg_1)));\n", nullptr);
        else if (k > 1) fDot.statements.emplace_back("bo_" + std::to_string(k) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(bo_" +
            std::to_string(k - 1) + ") | static_cast<std::uint32_t>(bg_" + std::to_string(k) + ")));\n", nullptr);
    }
    fDot.statements.emplace_back("out_vec = bo_11;\n", nullptr);

    // P10 BitInt extract with 64-bit index
    fDot.statements.emplace_back("unsigned _BitInt(224) tmp_bi{};\n", nullptr);
    fDot.statements.emplace_back(
        "{\n"
        "tmp_bi = static_cast<unsigned _BitInt(224)>((idx64 < 224 ? static_cast<unsigned _BitInt(224)>((static_cast<unsigned _BitInt(224)>(src_bi) >> static_cast<unsigned>(idx64))) : 0));\n"
        "}\n", nullptr);
    fDot.statements.emplace_back(
        "out_bit = static_cast<std::uint8_t>(((static_cast<std::uint32_t>((grh_runtime::loadBitIntLimb(tmp_bi, 0U) & 0x1ULL))) & 0x1ULL));\n",
        nullptr);

    auto fRef = fDot;
    std::vector<emit::ModelFunction> fns{fDot};
    const auto st = optimizeNodeFunctions(fns);
    assert(st.p13FrameDotOrTrees == 2 && st.p13FrameDotOrTerms == 20);
    assert(st.p10BitIntExtracts == 1);

    // Compile and run BOTH reference and optimized functions with `uint16_t` arrays and 64-bit OOB index!
    const auto tmp = getTmpDir();
    const auto cpp = tmp / "p13_exec.cpp";
    const auto bin = tmp / "p13_exec";
    std::ostringstream harness;
    harness << R"CPP(
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace grh_runtime {
template <typename T>
inline std::uint64_t loadBitIntLimb(const T& v, std::size_t byteOff) noexcept {
    std::uint64_t w = 0;
    if (byteOff < sizeof(T)) {
        const std::size_t n = (sizeof(T) - byteOff) < 8U ? (sizeof(T) - byteOff) : 8U;
        std::memcpy(&w, reinterpret_cast<const std::uint8_t*>(&v) + byteOff, n);
    }
    return w;
}
} // namespace grh_runtime

struct Frame16 {
    std::uint16_t grh_locals_40[16];
    std::uint16_t grh_locals_41[16];
};

static void run_ref(const Frame16& frame, unsigned _BitInt(224) src_bi, std::uint64_t idx64,
                    std::uint8_t& out_swar, std::uint8_t& out_vec, std::uint8_t& out_bit) {
)CPP" << joinFn(fRef) << R"CPP(
}

static void run_opt(const Frame16& frame, unsigned _BitInt(224) src_bi, std::uint64_t idx64,
                    std::uint8_t& out_swar, std::uint8_t& out_vec, std::uint8_t& out_bit) {
)CPP" << joinFn(fns[0]) << R"CPP(
}

int main() {
    Frame16 f{};
    for (int k = 0; k < 16; ++k) {
        f.grh_locals_40[k] = static_cast<std::uint16_t>(0x0500U + ((k * 37 + 5) & 0xFFU));
        f.grh_locals_41[k] = static_cast<std::uint16_t>(0x0900U + ((k * 53 + 11) & 0xFFU));
    }
    unsigned _BitInt(224) src = 0;
    src |= static_cast<unsigned _BitInt(224)>(1U);
    src |= (static_cast<unsigned _BitInt(224)>(1U) << 137U);

    const std::uint64_t idxs[] = {0ULL, 1ULL, 137ULL, 223ULL, 224ULL, 0x100000000ULL, 0x100000089ULL};
    for (std::uint64_t idx : idxs) {
        std::uint8_t rs = 0, rv = 0, rb = 0, os = 0, ov = 0, ob = 0;
        run_ref(f, src, idx, rs, rv, rb);
        run_opt(f, src, idx, os, ov, ob);
        assert(rs == os && rs != 0U);
        assert(rv == ov && rv != 0U);
        assert(rb == ob);
        if (idx >= 224ULL) assert(ob == 0U);
    }
    std::puts("[PASS] Compiled P13 FrameDotOr (uint16_t fallback) & BitInt 64-bit OOB index verified!");
    return 0;
}
)CPP";
    writeText(cpp, harness.str());
    const std::string cmd = findCompiler() + " -std=c++20 -O2 " + cpp.string() + " -o " + bin.string();
    assert(std::system(cmd.c_str()) == 0);
    assert(std::system(bin.string().c_str()) == 0);
}

// =============================================================================
// 4. Runtime SIMD Header/Source Portability Check (under -mno-avx512f!)
// =============================================================================
void testRuntimePortability() {
    const auto tmp = getTmpDir();
    const auto cpp = tmp / "p13_rt_port.cpp";
    const auto obj = tmp / "p13_rt_port.o";
    std::ostringstream src;
    src << kProgsynthRuntimeHeader << "\n" << kProgsynthRuntimeSource << "\n";
    writeText(cpp, src.str());
    const std::string cmd = findCompiler() + " -std=c++20 -O2 -mno-avx512f -c " +
                            cpp.string() + " -o " + obj.string();
    assert(std::system(cmd.c_str()) == 0);
    std::cout << "[PASS] P13 Test 4: Runtime SIMD header/source compiles cleanly under -mno-avx512f\n";
}

} // namespace

int main() {
    testPack72NegativeGuards();
    testCamGuardsAndPositive();
    testFrameDotOrAndBitIntCompiled();
    testRuntimePortability();
    std::cout << "[ALL-PASS] grhsim-progsynth-p13-test passed!\n";
    return 0;
}
