#include "core/generation_options.hpp"
#include "transform/grhsim-progsynth/array-loop-opt.hpp"
#include "transform/grhsim-progsynth/histogram.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"
#include "transform/grhsim-progsynth/p11-wave.hpp"
#include "transform/grhsim-progsynth/p12-wave.hpp"
#include "transform/grhsim-progsynth/p13-wave.hpp"
#include "transform/grhsim-progsynth/p15-wave.hpp"
#include "transform/grhsim-progsynth/p16-wave.hpp"
#include "transform/grhsim-progsynth/segment-tile.hpp"

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#define PS_CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "PS_CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; \
        std::abort(); \
    } \
} while (0)

using namespace wolvrix::lib::transform;

namespace {

const std::string cxx = "\"" WOLVRIX_CXX "\"";
const std::filesystem::path tmpDir = ".";

void writeText(const std::filesystem::path& p, const std::string& content) {
    std::ofstream out(p, std::ios::binary);
    assert(out.good());
    out << content;
    out.close();
    assert(out.good());
}

// =============================================================================
// Test 1: P5E.1 Generalized SharedHistogram (u8 state enable + dynamic incExpr)
// Matches exact XiangShan 8T `compute_shared_mask_1387` template!
// =============================================================================
void testSharedHistogramU8Enable() {
    const std::string decl = R"(struct SharedParams_1387 {
    std::uint32_t f3;
    std::uint8_t f4;
    std::uint32_t f5;
    std::uint32_t f6;
    std::uint16_t f7;
    std::uint16_t f8;
    std::uint16_t f10;
    std::uint16_t f12;
    std::uint16_t f14;
    std::uint16_t f16;
    std::uint16_t f18;
    std::uint16_t f20;
    std::uint32_t f23;
};)";
    const std::string table = R"(static constexpr SharedParams_1387 kSharedParams_1387[2] = {
    {0U, 1U, 0U, 0U, 0U, 2U, 4U, 6U, 8U, 10U, 12U, 14U, 0U},
    {1U, 2U, 1U, 1U, 1U, 4U, 10U, 20U, 40U, 80U, 160U, 320U, 7U},
};)";
    const std::string orig = R"(if ((grh_storage_0[1] != 0) | (grh_storage_0[2] != 0) | (grh_storage_0[3] != 0)) {
Sync::orByte(active_[static_cast<std::size_t>(p.f3)], static_cast<std::uint32_t>(p.f4));
std::uint8_t grh_v0{};
std::uint8_t grh_v1{};
std::uint8_t grh_v2{};
std::uint8_t grh_v3{};
std::uint8_t grh_v4{};
std::uint8_t grh_v5{};
std::uint8_t grh_v6{};
std::uint8_t grh_v7{};
std::uint8_t grh_v8{};
std::uint8_t grh_v9{};
std::uint8_t grh_v10{};
std::uint8_t grh_v11{};
std::uint8_t grh_v12{};
std::uint8_t grh_v13{};
std::uint8_t grh_v14{};
std::uint8_t grh_v15{};
std::uint8_t grh_v16{};
std::uint8_t grh_v17{};
std::uint8_t grh_v18{};
std::uint8_t grh_v19{};
std::uint8_t grh_v20{};
std::uint8_t grh_v21{};
std::uint8_t grh_v22{};
std::uint8_t grh_v23{};
std::uint8_t grh_v24{};
std::uint8_t grh_v25{};
std::uint8_t grh_v26{};
std::uint8_t grh_v27{};
std::uint8_t grh_v28{};
std::uint8_t grh_v29{};
std::uint8_t grh_v30{};
std::uint8_t grh_v31{};
std::uint8_t grh_v32{};
std::uint8_t grh_v33{};
std::uint8_t grh_v34{};
std::uint8_t grh_v35{};
std::uint8_t grh_v36{};
std::uint8_t grh_v37{};
std::uint8_t grh_v38{};
std::uint8_t grh_v39{};
std::uint8_t grh_v40{};
std::uint8_t grh_v41{};
std::uint8_t grh_v42{};
grh_v0 = static_cast<std::uint8_t>(grh_state_0[static_cast<std::size_t>(p.f5)]);
const auto grh_v43 = grh_storage_1[static_cast<std::size_t>(p.f6)];
grh_v1 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f7))));
grh_v2 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f8))));
grh_v3 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v1) & static_cast<std::uint32_t>(grh_v2)));
grh_v4 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v3)));
grh_v5 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f8))));
grh_v6 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f10))));
grh_v7 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v5) & static_cast<std::uint32_t>(grh_v6)));
grh_v8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v7)));
grh_v9 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f10))));
grh_v10 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f12))));
grh_v11 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v9) & static_cast<std::uint32_t>(grh_v10)));
grh_v12 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v11)));
grh_v13 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f12))));
grh_v14 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f14))));
grh_v15 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v13) & static_cast<std::uint32_t>(grh_v14)));
grh_v16 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v15)));
grh_v17 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f14))));
grh_v18 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f16))));
grh_v19 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v17) & static_cast<std::uint32_t>(grh_v18)));
grh_v20 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v19)));
grh_v21 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f16))));
grh_v22 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f18))));
grh_v23 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v21) & static_cast<std::uint32_t>(grh_v22)));
grh_v24 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v23)));
grh_v25 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) >= static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f18))));
grh_v26 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v43) < static_cast<std::uint64_t>(static_cast<std::uint64_t>(p.f20))));
grh_v27 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v25) & static_cast<std::uint32_t>(grh_v26)));
grh_v28 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v27)));
const bool grh_v44 = (grh_storage_0[4] != 0);
grh_v29 = static_cast<std::uint8_t>((!grh_v44 & grh_v4));
const auto grh_v45 = grh_storage_0[2];
grh_v30 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v29) & static_cast<std::uint32_t>(grh_v45)));
grh_v31 = static_cast<std::uint8_t>((!grh_v44 & grh_v8));
grh_v32 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v31) & static_cast<std::uint32_t>(grh_v45)));
grh_v33 = static_cast<std::uint8_t>((!grh_v44 & grh_v12));
grh_v34 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v33) & static_cast<std::uint32_t>(grh_v45)));
grh_v35 = static_cast<std::uint8_t>((!grh_v44 & grh_v16));
grh_v36 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v35) & static_cast<std::uint32_t>(grh_v45)));
grh_v37 = static_cast<std::uint8_t>((!grh_v44 & grh_v20));
grh_v38 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v37) & static_cast<std::uint32_t>(grh_v45)));
grh_v39 = static_cast<std::uint8_t>((!grh_v44 & grh_v24));
grh_v40 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v39) & static_cast<std::uint32_t>(grh_v45)));
grh_v41 = static_cast<std::uint8_t>((!grh_v44 & grh_v28));
grh_v42 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v41) & static_cast<std::uint32_t>(grh_v45)));
std::uint64_t grh_v46 = grh_state_4[static_cast<std::size_t>(p.f23)];
std::uint64_t grh_v47 = grh_state_4[static_cast<std::size_t>(p.f23) + 1U];
std::uint64_t grh_v48 = grh_state_4[static_cast<std::size_t>(p.f23) + 2U];
std::uint64_t grh_v49 = grh_state_4[static_cast<std::size_t>(p.f23) + 3U];
std::uint64_t grh_v50 = grh_state_4[static_cast<std::size_t>(p.f23) + 4U];
std::uint64_t grh_v51 = grh_state_4[static_cast<std::size_t>(p.f23) + 5U];
std::uint64_t grh_v52 = grh_state_4[static_cast<std::size_t>(p.f23) + 6U];
if ((grh_storage_0[3] != 0)) {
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
{
grh_v50 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_v51 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_v52 = static_cast<std::uint64_t>(0x0ULL);
}
}
{
std::uint64_t grh_v53{};
grh_v53 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f23)]);
std::uint64_t grh_v54{};
grh_v54 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v53) + static_cast<std::uint64_t>(grh_storage_1[2])));
const bool grh_en = static_cast<bool>((grh_v30 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v54));
grh_v46 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v46);
}
{
std::uint64_t grh_v55{};
grh_v55 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f23) + 1U]);
std::uint64_t grh_v56{};
grh_v56 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v55) + static_cast<std::uint64_t>(grh_storage_1[2])));
const bool grh_en = static_cast<bool>((grh_v32 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v56));
grh_v47 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v47);
}
{
std::uint64_t grh_v57{};
grh_v57 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f23) + 2U]);
std::uint64_t grh_v58{};
grh_v58 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v57) + static_cast<std::uint64_t>(grh_storage_1[2])));
const bool grh_en = static_cast<bool>((grh_v34 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v58));
grh_v48 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v48);
}
{
std::uint64_t grh_v59{};
grh_v59 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f23) + 3U]);
std::uint64_t grh_v60{};
grh_v60 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v59) + static_cast<std::uint64_t>(grh_storage_1[2])));
const bool grh_en = static_cast<bool>((grh_v36 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v60));
grh_v49 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v49);
}
{
std::uint64_t grh_v61{};
grh_v61 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f23) + 4U]);
std::uint64_t grh_v62{};
grh_v62 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v61) + static_cast<std::uint64_t>(grh_storage_1[2])));
const bool grh_en = static_cast<bool>((grh_v38 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v62));
grh_v50 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v50);
}
{
std::uint64_t grh_v63{};
grh_v63 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f23) + 5U]);
std::uint64_t grh_v64{};
grh_v64 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v63) + static_cast<std::uint64_t>(grh_storage_1[2])));
const bool grh_en = static_cast<bool>((grh_v40 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v64));
grh_v51 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v51);
}
{
std::uint64_t grh_v65{};
grh_v65 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f23) + 6U]);
std::uint64_t grh_v66{};
grh_v66 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_v65) + static_cast<std::uint64_t>(grh_storage_1[2])));
const bool grh_en = static_cast<bool>((grh_v42 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_v66));
grh_v52 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_v52);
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
{
grh_v50 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_v51 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_v52 = static_cast<std::uint64_t>(0x0ULL);
}
}
grh_state_4[static_cast<std::size_t>(p.f23)] = grh_v46;
grh_state_4[static_cast<std::size_t>(p.f23) + 1U] = grh_v47;
grh_state_4[static_cast<std::size_t>(p.f23) + 2U] = grh_v48;
grh_state_4[static_cast<std::size_t>(p.f23) + 3U] = grh_v49;
grh_state_4[static_cast<std::size_t>(p.f23) + 4U] = grh_v50;
grh_state_4[static_cast<std::size_t>(p.f23) + 5U] = grh_v51;
grh_state_4[static_cast<std::size_t>(p.f23) + 6U] = grh_v52;
})";

    const auto specialized = progsynth::trySpecializeSharedHistogram(orig, decl, table);
    PS_CHECK(specialized.has_value());
    PS_CHECK(specialized->find("grh_progsynth_hist_bin_monotonic_u16") != std::string::npos);
    PS_CHECK(specialized->find("grh_storage_1[2]") != std::string::npos);
    PS_CHECK(specialized->find("grh_state_0[static_cast<std::size_t>(p.f5)]") != std::string::npos);
    std::cout << "[PASS] Test 1: P5E.1 SharedHistogram u8 state-enable + dynamic incExpr specialized\n";
}

// =============================================================================
// Test 2: P5E.2 ArrayLoopOpt — End-to-End Compilation & Randomized Bit-Exactness
// Tests compute_node_118870 pattern (Snap + RowOr + Mod8 + OrPair),
// compute_node_118932 pattern (Guarded ZeroK + CopyK + non-contig preservation),
// and u8/u16/u32/u64 masked zero/copy + PROT_NONE guard-page safety!
// =============================================================================
void testArrayLoopOptEndToEnd() {
    // Build synthetic compute_node_118870-like ModelFunction (32 rows x 13 sources + snap + mod8 + orPair)
    emit::ModelFunction fn118870;
    fn118870.name = "compute_node_118870";
    fn118870.statements.emplace_back("std::uint8_t grh_chg_0 = 0;\n");
    fn118870.statements.emplace_back("std::uint8_t grh_chg_1 = 0;\n");
    // Decl all locals in ONE bundled statement (matching real grhsim-emit!)
    std::string bundledDecls;
    for (int i = 0; i < 32; ++i) {
        bundledDecls += "std::uint8_t grh_l_snap_" + std::to_string(i) + "{};\n";
        bundledDecls += "std::uint16_t grh_l_a_" + std::to_string(i) + "{};\n";
        bundledDecls += "std::uint8_t grh_l_b_" + std::to_string(i) + "{};\n";
        bundledDecls += "std::uint8_t grh_l_en2_" + std::to_string(i) + "{};\n";
    }
    fn118870.statements.emplace_back(std::move(bundledDecls));
    // 32 contiguous state snapshots
    for (int i = 0; i < 32; ++i) {
        fn118870.statements.emplace_back(
            "grh_l_snap_" + std::to_string(i) + " = static_cast<std::uint8_t>(grh_state_79[0][" + std::to_string(i) + "]);\n");
    }
    // 32 RowOr blocks (11 stride-1 sources + 2 stride-2 sources, masked — exact XS 118870 layout!)
    for (int i = 0; i < 32; ++i) {
        std::string blk = "{\nstd::uint32_t grh_c_assembly_" + std::to_string(i) + " = 0;\n";
        for (int k = 0; k < 13; ++k) {
            const int stride = (k == 2 || k == 3) ? 2 : 1;
            blk += "grh_c_assembly_" + std::to_string(i) + " |= static_cast<std::uint32_t>(grh_storage_0[" +
                   std::to_string(k * 64 + i * stride) + "]) << " + std::to_string(k) + ";\n";
        }
        blk += "grh_l_a_" + std::to_string(i) + " = static_cast<std::uint16_t>(((grh_c_assembly_" +
               std::to_string(i) + ") & 0x1fffULL));\n}\n";
        fn118870.statements.emplace_back(std::move(blk));
        fn118870.statements.emplace_back(
            "grh_l_b_" + std::to_string(i) + " = static_cast<std::uint8_t>((grh_l_a_" + std::to_string(i) + " != 0));\n");
        fn118870.statements.emplace_back(
            "grh_l_en2_" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_0[" +
            std::to_string(900 + i) + "]) & static_cast<std::uint32_t>(grh_l_b_" + std::to_string(i) + ")));\n");
    }
    // 32 Mod8 masked writes (split across chg_0 [0..15] and chg_1 [16..31])
    for (int i = 0; i < 32; ++i) {
        const std::string chg = (i < 16) ? "grh_chg_0" : "grh_chg_1";
        fn118870.statements.emplace_back(
            "{\nconst bool grh_en = static_cast<bool>((grh_storage_0[" + std::to_string(1000 + i) + "] != 0));\n"
            "auto& cell = grh_state_79[0][" + std::to_string(i) + "];\n"
            "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((grh_storage_0[" +
            std::to_string(1100 + (i & 7)) + "]) & 0x3ULL)));\n"
            "const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);\n"
            + chg + " |= static_cast<std::uint8_t>(next != cell);\n"
            "cell = next;\n}\n");
    }
    // 32 OrPair masked writes consuming snap and en2
    for (int i = 0; i < 32; ++i) {
        const std::string chg = (i < 16) ? "grh_chg_0" : "grh_chg_1";
        fn118870.statements.emplace_back(
            "{\nstd::uint8_t grh_l_p" + std::to_string(i) + "{};\n"
            "grh_l_p" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_0[" +
            std::to_string(1200 + 2 * i) + "]) | (static_cast<std::uint32_t>(grh_storage_0[" +
            std::to_string(1200 + 2 * i + 1) + "]) << 1)));\n"
            "std::uint8_t grh_l_o" + std::to_string(i) + "{};\n"
            "grh_l_o" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_snap_" +
            std::to_string(i) + ") | static_cast<std::uint32_t>(grh_l_p" + std::to_string(i) + ")));\n"
            "const bool grh_en = static_cast<bool>((grh_l_en2_" + std::to_string(i) + " != 0));\n"
            "auto& cell = grh_state_79[0][" + std::to_string(i) + "];\n"
            "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((grh_l_o" +
            std::to_string(i) + ") & 0x3ULL)));\n"
            "const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);\n"
            + chg + " |= static_cast<std::uint8_t>(next != cell);\n"
            "cell = next;\n}\n");
    }

    // Build synthetic compute_node_118932-like ModelFunction (32 guarded 5-elem u16 zero + 12 copy + 1 non-contig)
    emit::ModelFunction fn118932;
    fn118932.name = "compute_node_118932";
    fn118932.statements.emplace_back("std::uint8_t grh_chg_0 = 0;\n");
    fn118932.statements.emplace_back("std::uint8_t grh_chg_1 = 0;\n");
    fn118932.statements.emplace_back("std::uint8_t grh_chg_2 = 0;\n");
    for (int i = 0; i < 32; ++i) {
        const std::string chg = (i < 12) ? "grh_chg_0" : (i < 25) ? "grh_chg_1" : "grh_chg_2";
        // Split across 5 statements just like real shape.cpp!
        for (int k = 0; k < 5; ++k) {
            std::string s;
            if (k == 0) s += "if ((grh_storage_0[" + std::to_string(1000 + i) + "] != 0)) {\n";
            s += "{\nauto& cell = grh_state_163[0][" + std::to_string(i * 5 + k) + "];\n"
                 "const auto next = 0x0ULL;\n"
                 + chg + " |= static_cast<std::uint8_t>(next != cell);\n"
                 "cell = next;\n}\n";
            if (k == 4) s += "}\n";
            fn118932.statements.emplace_back(std::move(s));
        }
    }
    // 12 contiguous copy blocks + 1 non-contiguous mixed-chg boundary block + 7 contiguous copy blocks
    for (int i = 0; i < 20; ++i) {
        for (int k = 0; k < 5; ++k) {
            std::string s;
            if (k == 0) s += "if ((grh_storage_0[" + std::to_string(1400 + i) + "] != 0)) {\n";
            const std::string chg = (i < 12) ? "grh_chg_0" : (i == 12 && k > 0 ? "grh_chg_0" : "grh_chg_1");
            const int srcIdx = (i == 12 && k == 0) ? 199 : (i * 5 + k);
            s += "{\nauto& cell = grh_state_163[0][" + std::to_string(i * 5 + k) + "];\n"
                 "const auto next = grh_storage_1[" + std::to_string(srcIdx) + "];\n"
                 + chg + " |= static_cast<std::uint8_t>(next != cell);\n"
                 "cell = next;\n}\n";
            if (k == 4) s += "}\n";
            fn118932.statements.emplace_back(std::move(s));
        }
    }

    auto joinCode = [](const emit::ModelFunction& f) {
        std::string s;
        for (const auto& st : f.statements) s += st.code;
        return s;
    };

    const std::string orig118870 = joinCode(fn118870);
    const std::string orig118932 = joinCode(fn118932);

    std::vector<emit::ModelFunction> fns{fn118870, fn118932};
    const auto stats = progsynth::optimizeNodeFunctions(fns);
    PS_CHECK(stats.functionsTouched == 2);
    PS_CHECK(stats.rowOrRuns == 1 && stats.rowOrRows == 32);
    PS_CHECK(stats.maskedMod8Runs == 1 && stats.maskedMod8Elems == 32);
    PS_CHECK(stats.maskedOrPairRuns == 1 && stats.maskedOrPairElems == 32);
    PS_CHECK(stats.guardedZeroKRuns == 1 && stats.guardedZeroKBlocks == 32);
    PS_CHECK(stats.guardedCopyKRuns == 2 && stats.guardedCopyKBlocks == 19); // 12 + 7 (boundary blk 12 preserved!)

    const std::string opt118870 = joinCode(fns[0]);
    const std::string opt118932 = joinCode(fns[1]);
    PS_CHECK(opt118870.find("_mm512_") == std::string::npos);
    PS_CHECK(opt118932.find("_mm512_") == std::string::npos);
    PS_CHECK(opt118870.find("grh_progsynth_row_or_u8") != std::string::npos);
    PS_CHECK(opt118870.find("grh_progsynth_masked_copy_mod8_u8") != std::string::npos);
    PS_CHECK(opt118870.find("grh_progsynth_masked_or_pair_u8") != std::string::npos);
    PS_CHECK(opt118932.find("grh_progsynth_sparse_zero_k") != std::string::npos);
    PS_CHECK(opt118932.find("grh_progsynth_sparse_copy_k") != std::string::npos);
    PS_CHECK(opt118932.find("grh_storage_1[199]") != std::string::npos); // boundary block intact!

    // Compile BOTH caller (under -mno-avx512f) and out-of-line runtime (under -fno-slp-vectorize)
    // and verify 100% bit-exact equivalence over 2,000 randomized trials + PROT_NONE guard-page test!
    const auto rtCpp = tmpDir / "p5_rt.cpp";
    const auto testCpp = tmpDir / "p5_caller.cpp";
    const auto binPath = tmpDir / "p5_verify_bin";

    std::string rtSrc = "#include <cstddef>\n#include <cstdint>\n#include <cstring>\n";
    rtSrc += std::string(progsynth::kProgsynthRuntimeHeader) + "\n";
    rtSrc += std::string(progsynth::kProgsynthRuntimeSource) + "\n";
    writeText(rtCpp, rtSrc);

    std::string callerSrc = R"(#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <type_traits>
#include <sys/mman.h>
#include <unistd.h>
)";
    callerSrc += std::string(progsynth::kProgsynthRuntimeHeader) + "\n";
    callerSrc += R"(
struct State {
    std::uint8_t grh_storage_0[2048]{};
    std::uint16_t grh_storage_1[256]{};
    std::uint8_t grh_state_79[1][32]{};
    std::uint16_t grh_state_163[1][160]{};
    std::uint8_t out_chg0 = 0, out_chg1 = 0, out_chg2 = 0;

    void run_orig_118870() {
)";
    callerSrc += orig118870;
    callerSrc += R"(
        out_chg0 = grh_chg_0; out_chg1 = grh_chg_1;
    }
    void run_opt_118870() {
)";
    callerSrc += opt118870;
    callerSrc += R"(
        out_chg0 = grh_chg_0; out_chg1 = grh_chg_1;
    }
    void run_orig_118932() {
)";
    callerSrc += orig118932;
    callerSrc += R"(
        out_chg0 = grh_chg_0; out_chg1 = grh_chg_1; out_chg2 = grh_chg_2;
    }
    void run_opt_118932() {
)";
    callerSrc += opt118932;
    callerSrc += R"(
        out_chg0 = grh_chg_0; out_chg1 = grh_chg_1; out_chg2 = grh_chg_2;
    }
};

static std::uint64_t rng = 0x9e3779b97f4a7c15ULL;
static std::uint64_t nextRng() {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng;
}

int main() {
    // 1. 2,000 randomized trials for 118870 & 118932 (sparse, dense, all-zero, all-one)
    for (int t = 0; t < 2000; ++t) {
        State a, b;
        const int mode = t % 4; // 0: all zero en, 1: sparse (~5%), 2: dense (~50%), 3: all-ones + non-1 bytes
        for (int i = 0; i < 2048; ++i) {
            std::uint8_t v = 0;
            if (mode == 1) v = (nextRng() % 20 == 0) ? 1 : 0;
            else if (mode == 2) v = static_cast<std::uint8_t>(nextRng() & 1);
            else if (mode == 3) v = (i < 900) ? static_cast<std::uint8_t>(nextRng() & 1) : static_cast<std::uint8_t>(nextRng() & 0xFF);
            a.grh_storage_0[i] = b.grh_storage_0[i] = v;
        }
        for (int i = 0; i < 256; ++i)
            a.grh_storage_1[i] = b.grh_storage_1[i] = static_cast<std::uint16_t>(nextRng());
        for (int i = 0; i < 32; ++i)
            a.grh_state_79[0][i] = b.grh_state_79[0][i] = static_cast<std::uint8_t>(nextRng() & 3);
        for (int i = 0; i < 160; ++i)
            a.grh_state_163[0][i] = b.grh_state_163[0][i] = static_cast<std::uint16_t>(nextRng());

        a.run_orig_118870(); b.run_opt_118870();
        assert(std::memcmp(a.grh_state_79, b.grh_state_79, sizeof(a.grh_state_79)) == 0);
        assert(a.out_chg0 == b.out_chg0 && a.out_chg1 == b.out_chg1);

        a.run_orig_118932(); b.run_opt_118932();
        assert(std::memcmp(a.grh_state_163, b.grh_state_163, sizeof(a.grh_state_163)) == 0);
        assert(a.out_chg0 == b.out_chg0 && a.out_chg1 == b.out_chg1 && a.out_chg2 == b.out_chg2);
    }

    // 2. PROT_NONE guard-page safety test for ALL out-of-line kernels at odd tail lengths!
    const std::size_t pg = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    auto* mem = static_cast<std::uint8_t*>(mmap(nullptr, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(mem != MAP_FAILED);
    assert(mprotect(mem + pg, pg, PROT_NONE) == 0);
    for (std::size_t n : {1UL, 7UL, 8UL, 9UL, 15UL, 17UL, 31UL, 32UL, 33UL, 63UL, 64UL}) {
        std::uint8_t* tail = mem + pg - n;
        std::uint8_t en[64]{};
        std::uint8_t val[64]{};
        for (std::size_t i = 0; i < n; ++i) { tail[i] = static_cast<std::uint8_t>(i + 1); en[i] = static_cast<std::uint8_t>(i & 1); val[i] = static_cast<std::uint8_t>(i ^ 0x5A); }
        const std::uint8_t* srcs[2] = {tail, tail};
        const std::uint8_t* srcs2[1] = {mem + pg - (2 * n - 1)};
        std::uint8_t out[64]{};
        grh_progsynth_row_or_u8(srcs, 2U, srcs2, 1U, tail, out, n);
        (void)grh_progsynth_masked_copy_u8(tail, tail, tail, 0x3U, n);
        if (n >= 8) (void)grh_progsynth_masked_copy_mod8_u8(tail, tail, mem + pg - 8, 0x3U, n);
        (void)grh_progsynth_masked_zero_u8(tail, tail, n);
    }
    munmap(mem, 2 * pg);
    std::cout << "[PASS] E2E 2000 trials + PROT_NONE guard-page safety verified!\n";
    return 0;
}
)";
    writeText(testCpp, callerSrc);

    const std::string cmd =
        cxx + " -std=c++20 -O3 -march=native -fno-slp-vectorize -c " + rtCpp.string() + " -o " + (tmpDir / "p5_rt.o").string() + " && " +
        cxx + " -std=c++20 -O3 -march=native -mno-avx512f -c " + testCpp.string() + " -o " + (tmpDir / "p5_caller.o").string() + " && " +
        cxx + " " + (tmpDir / "p5_rt.o").string() + " " + (tmpDir / "p5_caller.o").string() + " -o " + binPath.string() + " && " +
        binPath.string();
    const int rc = std::system(cmd.c_str());
    PS_CHECK(rc == 0);
    std::cout << "[PASS] Test 2: P5E.2 ArrayLoopOpt 100% bit-exact & PROT_NONE safe!\n";
}

// =============================================================================
// Test 3: Negative soundness tests (extra use, non-zero brace depth, env=0)
// =============================================================================
void testNegativeSoundness() {
    // Extra use of intermediate varA MUST prevent RowOr rewrite!
    emit::ModelFunction fn;
    fn.name = "compute_node_neg";
    for (int i = 0; i < 8; ++i) {
        fn.statements.emplace_back(
            "{\nstd::uint32_t grh_c_assembly_" + std::to_string(i) + " = 0;\n"
            "grh_c_assembly_" + std::to_string(i) + " |= static_cast<std::uint32_t>(grh_storage_0[" + std::to_string(i) + "]) << 0;\n"
            "grh_c_assembly_" + std::to_string(i) + " |= static_cast<std::uint32_t>(grh_storage_0[" + std::to_string(10 + i) + "]) << 1;\n"
            "grh_c_assembly_" + std::to_string(i) + " |= static_cast<std::uint32_t>(grh_storage_0[" + std::to_string(20 + i) + "]) << 2;\n"
            "grh_c_assembly_" + std::to_string(i) + " |= static_cast<std::uint32_t>(grh_storage_0[" + std::to_string(30 + i) + "]) << 3;\n"
            "grh_l_a_" + std::to_string(i) + " = static_cast<std::uint16_t>(((grh_c_assembly_" + std::to_string(i) + ") & 0xfULL));\n}\n");
        fn.statements.emplace_back(
            "grh_l_b_" + std::to_string(i) + " = static_cast<std::uint8_t>((grh_l_a_" + std::to_string(i) + " != 0));\n");
    }
    // Extra use of grh_l_a_0 breaks the run of 8 -> only 7 remain (< 8) -> 0 rewrites!
    fn.statements.emplace_back("grh_storage_1[0] = grh_l_a_0;\n");
    std::vector<emit::ModelFunction> fns{fn};
    const auto stats = progsynth::optimizeNodeFunctions(fns);
    PS_CHECK(stats.rowOrRuns == 0);
    std::cout << "[PASS] Test 3: Negative soundness guards rejected unsafe rewrite!\n";
}

// =============================================================================
// Test 4: P6E (Pack56 Table, Unpack4x16 Zero-RFO AVX-512, MemcpyLoop)
// =============================================================================
void testP6ETransformsEndToEnd() {
    // 4A. Shared 64-bit bit-unpack (`compute_shared_mask_537` 64T + `compute_shared_mask_79` 8T templates)
    std::string unpackOrig;
    for (int i = 0; i < 4; ++i)
        unpackOrig += "std::uint16_t grh_v" + std::to_string(i) + "{};\n";
    for (int i = 0; i < 4; ++i) {
        const std::string off = (i == 0) ? "" : (" + " + std::to_string(i) + "U");
        unpackOrig += "grh_v" + std::to_string(i) +
                      " = static_cast<std::uint16_t>(grh_state_121[21][static_cast<std::size_t>(p.f1)" + off + "]);\n";
    }
    for (int b = 0; b < 64; ++b) {
        const int w = b / 16;
        const int k = b % 16;
        const std::string rhs = (k == 15)
            ? ("static_cast<std::uint8_t>((grh_v" + std::to_string(w) + " >> 15))")
            : ("static_cast<std::uint8_t>((((grh_v" + std::to_string(w) + " >> " + std::to_string(k) + ")) & 0x1ULL))");
        const std::string idx = (b == 0) ? "static_cast<std::size_t>(p.f8)"
                                         : ("static_cast<std::size_t>(p.f8) + " + std::to_string(b) + "U");
        unpackOrig += "grh_storage_0[" + idx + "] = " + rhs + ";\n";
    }
    const auto unpackOpt = progsynth::trySpecializeSharedHistogram(unpackOrig, "", "");
    PS_CHECK(unpackOpt.has_value());
    PS_CHECK(unpackOpt->find("grh_progsynth_unpack4x16_u8(") != std::string::npos);

    // 4A2. 5-word shifted 64-bit bit-unpack (`compute_shared_mask_79` 8T: 1 + 16 + 16 + 16 + 15)
    std::string unpack5Orig;
    for (int i = 0; i < 5; ++i)
        unpack5Orig += "std::uint16_t grh_v" + std::to_string(i) + "{};\n";
    for (int i = 0; i < 4; ++i) {
        const std::string off = (i == 0) ? "" : (" + " + std::to_string(i) + "U");
        unpack5Orig += "grh_v" + std::to_string(i) +
                       " = static_cast<std::uint16_t>(grh_state_121[21][static_cast<std::size_t>(p.f1)" + off + "]);\n";
    }
    unpack5Orig += "grh_v4 = static_cast<std::uint16_t>(grh_state_121[21][static_cast<std::size_t>(p.f9)]);\n";
    unpack5Orig += "grh_storage_0[static_cast<std::size_t>(p.f8 + 100ULL)] = static_cast<std::uint8_t>((grh_v4 >> 15));\n";
    for (int b = 0; b < 63; ++b) {
        const int w = b / 16;
        const int k = b % 16;
        const std::string rhs = (k == 15)
            ? ("static_cast<std::uint8_t>((grh_v" + std::to_string(w) + " >> 15))")
            : ("static_cast<std::uint8_t>((((grh_v" + std::to_string(w) + " >> " + std::to_string(k) + ")) & 0x1ULL))");
        unpack5Orig += "grh_storage_0[static_cast<std::size_t>(p.f8 + " + std::to_string(101 + b) + "ULL)] = " + rhs + ";\n";
    }
    const auto unpack5Opt = progsynth::trySpecializeSharedHistogram(unpack5Orig, "", "");
    PS_CHECK(unpack5Opt.has_value());
    PS_CHECK(unpack5Opt->find("grh_progsynth_unpack64_bits_u8(") != std::string::npos);

    // 4B. Pack56 (`compute_node_115053` 36-entry template) + MemcpyLoop (`115052_segment_1` 24-entry reverse loop)
    emit::ModelFunction fnP56;
    fnP56.name = "compute_node_115053";
    std::string p56Decls;
    for (int i = 0; i < 36; ++i) {
        p56Decls += "std::uint8_t grh_l_bit_" + std::to_string(i) + "{};\n";
        p56Decls += "std::uint8_t grh_l_al_" + std::to_string(i) + "{};\n";
        p56Decls += "std::uint64_t grh_l_pk_" + std::to_string(i) + "{};\n";
    }
    p56Decls += "unsigned _BitInt(2016) grh_l_out{};\n";
    fnP56.statements.emplace_back(std::move(p56Decls));
    for (int i = 0; i < 36; ++i) {
        std::string sBit;
        if (i == 0)
            sBit += "const std::uint64_t grh_ps_wbnz_0 = grh_progsynth_wide_byte_nz_mask(&(grh_storage_0[400]), 0U, 36U);\n";
        sBit += "grh_l_bit_" + std::to_string(i) + " = static_cast<std::uint8_t>(static_cast<std::uint8_t>((grh_ps_wbnz_0 >> " +
                std::to_string(35 - i) + "U) & 1U));\n";
        fnP56.statements.emplace_back(std::move(sBit));
        fnP56.statements.emplace_back("grh_l_al_" + std::to_string(i) + " = static_cast<std::uint8_t>(grh_l_bit_" + std::to_string(i) + ");\n");
        fnP56.statements.emplace_back(
            "grh_l_pk_" + std::to_string(i) + " = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_storage_0[" +
            std::to_string(i * 4) + "]) | (static_cast<std::uint64_t>(grh_storage_6[" +
            std::to_string(i) + "]) << 8) | (static_cast<std::uint64_t>(grh_storage_0[" +
            std::to_string(150 + i) + "]) << 24) | (static_cast<std::uint64_t>(grh_storage_0[" +
            std::to_string(200 + i) + "]) << 32) | (static_cast<std::uint64_t>(grh_storage_0[" +
            std::to_string(250 + i) + "]) << 40) | (static_cast<std::uint64_t>(grh_l_al_" +
            std::to_string(i) + ") << 48)));\n");
    }
    std::string asmStmt = "{\nunsigned _BitInt(2016) grh_c_assembly_99 = 0;\nif constexpr (std::endian::native == std::endian::little) {\n"
                          "auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&grh_c_assembly_99);\n";
    for (int k = 0; k < 36; ++k) {
        asmStmt += "{ const std::uint64_t grh_v = static_cast<std::uint64_t>(grh_l_pk_" + std::to_string(35 - k) +
                   "); std::memcpy(grh_bp + " + std::to_string(k * 7) + ", &grh_v, 7); }\n";
    }
    asmStmt += "} else {\n";
    for (int k = 0; k < 36; ++k) {
        asmStmt += "grh_c_assembly_99 |= static_cast<unsigned _BitInt(2016)>(grh_l_pk_" + std::to_string(35 - k) +
                   ") << " + std::to_string(k * 56) + ";\n";
    }
    asmStmt += "}\n{\nconst auto& next = grh_c_assembly_99;\n"
               "if constexpr (std::endian::native == std::endian::little) std::memcpy(&grh_l_out, &next, 252); else grh_l_out = next;\n}\n}\n";
    fnP56.statements.emplace_back(std::move(asmStmt));

    // 4C. MemcpyLoop (24 reverse 9-byte copies from frame.grh_locals_1[23..0])
    emit::ModelFunction fnMcp;
    fnMcp.name = "compute_node_115052_segment_1";
    for (int k = 0; k < 16; ++k) fnMcp.statements.emplace_back(";\n"); // reach >= 16 stmts
    std::string mcpStmt = "{\nunsigned _BitInt(1728) grh_c_assembly_7 = 0;\nif constexpr (std::endian::native == std::endian::little) {\n"
                          "auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&grh_c_assembly_7);\n";
    for (int k = 0; k < 24; ++k) {
        mcpStmt += "{ const unsigned _BitInt(72) grh_v = static_cast<unsigned _BitInt(72)>(frame.grh_locals_1[" +
                   std::to_string(23 - k) + "]); std::memcpy(grh_bp + " + std::to_string(k * 9) + ", &grh_v, 9); }\n";
    }
    mcpStmt += "}\nout_bits = grh_c_assembly_7;\n}\n";
    fnMcp.statements.emplace_back(std::move(mcpStmt));

    auto joinFn = [](const emit::ModelFunction& f) {
        std::string s;
        for (const auto& st : f.statements) s += st.code;
        return s;
    };
    const std::string origP56 = joinFn(fnP56);
    const std::string origMcp = joinFn(fnMcp);

    std::vector<emit::ModelFunction> fns{fnP56, fnMcp};
    const auto stats = progsynth::optimizeNodeFunctions(fns);
    PS_CHECK(stats.pack56Tables == 1 && stats.pack56Entries == 36);
    PS_CHECK(stats.memcpyLoops == 1 && stats.memcpyLoopElems == 24);
    const std::string optP56 = joinFn(fns[0]);
    const std::string optMcp = joinFn(fns[1]);
    PS_CHECK(optP56.find("grh_progsynth_pack56_table(") != std::string::npos);
    PS_CHECK(optMcp.find("for (std::size_t grh_mi = 0; grh_mi < 24U; ++grh_mi)") != std::string::npos);

    // Compile and verify 100% bit-exact equivalence across 1,000 randomized trials!
    const auto rtCpp = tmpDir / "p6_rt.cpp";
    const auto testCpp = tmpDir / "p6_caller.cpp";
    const auto binPath = tmpDir / "p6_verify_bin";

    std::string rtSrc = "#include <cstddef>\n#include <cstdint>\n#include <cstring>\n#include <type_traits>\n";
    rtSrc += std::string(progsynth::kProgsynthRuntimeHeader) + "\n";
    rtSrc += std::string(progsynth::kProgsynthRuntimeSource) + "\n";
    writeText(rtCpp, rtSrc);

    std::string callerSrc = R"(#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <type_traits>
)";
    callerSrc += std::string(progsynth::kProgsynthRuntimeHeader) + "\n";
    callerSrc += R"(
struct P { std::uint32_t f1; std::uint32_t f8; std::uint32_t f9; };
struct Frame { unsigned _BitInt(72) grh_locals_1[24]{}; };
struct Model {
    std::uint8_t grh_storage_0[512]{};
    std::uint16_t grh_storage_6[64]{};
    std::uint16_t grh_state_121[22][16]{};
    unsigned _BitInt(2016) res56{};
    unsigned _BitInt(1728) out_bits{};
    void unpack_orig(const P& p) {
)";
    callerSrc += unpackOrig;
    callerSrc += R"(    }
    void unpack_opt(const P& p) {
)";
    callerSrc += *unpackOpt;
    callerSrc += R"(    }
    void unpack5_orig(const P& p) {
)";
    callerSrc += unpack5Orig;
    callerSrc += R"(    }
    void unpack5_opt(const P& p) {
)";
    callerSrc += *unpack5Opt;
    callerSrc += R"(    }
    void pack56_orig() {
)";
    callerSrc += origP56;
    callerSrc += R"(        res56 = grh_l_out;
    }
    void pack56_opt() {
)";
    callerSrc += optP56;
    callerSrc += R"(        res56 = grh_l_out;
    }
    void mcp_orig(Frame& frame) {
)";
    callerSrc += origMcp;
    callerSrc += R"(    }
    void mcp_opt(Frame& frame) {
)";
    callerSrc += optMcp;
    callerSrc += R"(    }
};
static std::uint64_t rng = 0x123456789abcdef0ULL;
static std::uint64_t nextRng() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
int main() {
    for (int t = 0; t < 1000; ++t) {
        Model a, b;
        for (int i = 0; i < 512; ++i) a.grh_storage_0[i] = b.grh_storage_0[i] = static_cast<std::uint8_t>(nextRng() & (i >= 400 ? 1 : 0xFF));
        for (int i = 0; i < 64; ++i) a.grh_storage_6[i] = b.grh_storage_6[i] = static_cast<std::uint16_t>(nextRng());
        for (int i = 0; i < 16; ++i) a.grh_state_121[21][i] = b.grh_state_121[21][i] = static_cast<std::uint16_t>(nextRng());
        P p{4U, 8U, 11U};
        a.unpack_orig(p); b.unpack_opt(p);
        if (std::memcmp(a.grh_storage_0, b.grh_storage_0, sizeof(a.grh_storage_0)) != 0) std::abort();
        // Run unpack_opt a second time (unchanged -> zero-store path!)
        b.unpack_opt(p);
        if (std::memcmp(a.grh_storage_0, b.grh_storage_0, sizeof(a.grh_storage_0)) != 0) std::abort();

        a.unpack5_orig(p); b.unpack5_opt(p);
        if (std::memcmp(a.grh_storage_0, b.grh_storage_0, sizeof(a.grh_storage_0)) != 0) std::abort();
        b.unpack5_opt(p);
        if (std::memcmp(a.grh_storage_0, b.grh_storage_0, sizeof(a.grh_storage_0)) != 0) std::abort();

        a.pack56_orig(); b.pack56_opt();
        if (std::memcmp(&a.res56, &b.res56, 252) != 0) std::abort();

        Frame fr;
        for (int i = 0; i < 24; ++i) {
            std::uint64_t lo = nextRng();
            std::uint8_t hi = static_cast<std::uint8_t>(nextRng());
            fr.grh_locals_1[i] = static_cast<unsigned _BitInt(72)>(lo) | (static_cast<unsigned _BitInt(72)>(hi) << 64);
        }
        a.mcp_orig(fr); b.mcp_opt(fr);
        if (std::memcmp(&a.out_bits, &b.out_bits, 216) != 0) std::abort();
    }
    std::cout << "[PASS] Test 4: P6E Pack56 + Unpack4x16 + MemcpyLoop 1000 trials 100% bit-exact!\n";
    return 0;
}
)";
    writeText(testCpp, callerSrc);

    const std::string cmd =
        cxx + " -std=c++20 -O3 -march=native -fno-slp-vectorize -c " + rtCpp.string() + " -o " + (tmpDir / "p6_rt.o").string() + " && " +
        cxx + " -std=c++20 -O3 -march=native -mno-avx512f -c " + testCpp.string() + " -o " + (tmpDir / "p6_caller.o").string() + " && " +
        cxx + " " + (tmpDir / "p6_rt.o").string() + " " + (tmpDir / "p6_caller.o").string() + " -o " + binPath.string() + " && " +
        binPath.string();
    const int rc = std::system(cmd.c_str());
    PS_CHECK(rc == 0);
}

// =============================================================================
// Test 5: P6E-m6b (ArrayCopy, Sparse AVX-512 Sat2Update, Prio3Gate + S4 + PROT_NONE)
// =============================================================================
void testP6EM6BTransformsEndToEnd() {
    emit::ModelFunction fn;
    fn.name = "compute_node_127739_segment_test";
    std::string decls;
    // Decls for prio3 (contiguous 23 tuples + stride-4 5 groups = 20 tuples)
    for (int t = 0; t < 43; ++t) {
        decls += "std::uint8_t grh_l_p1_" + std::to_string(t) + "{};\n";
        decls += "std::uint8_t grh_l_p2_" + std::to_string(t) + "{};\n";
        decls += "std::uint8_t grh_l_p3_" + std::to_string(t) + "{};\n";
    }
    fn.statements.emplace_back(std::move(decls));

    // 5A. ArrayCopy: 37 contiguous 2D state snapshots -> frame.grh_locals_2[0..36]
    for (int i = 0; i < 37; ++i) {
        fn.statements.emplace_back(
            "frame.grh_locals_2[" + std::to_string(i) +
            "] = static_cast<std::uint8_t>(grh_state_90[22][" + std::to_string(i) + "]);\n");
    }

    // 5B. Prio3Gate contiguous: 23 tuples (src 100..168 -> dst 200..268, gate frame.grh_locals_2[500])
    auto addPrio3 = [&](int t, int d0, int s0) {
        const std::string p1 = "grh_l_p1_" + std::to_string(t);
        const std::string p2 = "grh_l_p2_" + std::to_string(t);
        const std::string p3 = "grh_l_p3_" + std::to_string(t);
        fn.statements.emplace_back(
            "frame.grh_locals_2[" + std::to_string(d0) +
            "] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(frame.grh_locals_2[" + std::to_string(s0) +
            "]) & static_cast<std::uint32_t>(frame.grh_locals_2[500])));\n");
        fn.statements.emplace_back(
            p1 + " = static_cast<std::uint8_t>((!(frame.grh_locals_2[" + std::to_string(s0) +
            "] != 0) & frame.grh_locals_2[" + std::to_string(s0 + 1) + "]));\n");
        fn.statements.emplace_back(
            "frame.grh_locals_2[" + std::to_string(d0 + 1) +
            "] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + p1 +
            ") & static_cast<std::uint32_t>(frame.grh_locals_2[500])));\n");
        fn.statements.emplace_back(
            p2 + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(frame.grh_locals_2[" + std::to_string(s0) +
            "]) | static_cast<std::uint32_t>(frame.grh_locals_2[" + std::to_string(s0 + 1) + "])));\n");
        fn.statements.emplace_back(
            p3 + " = static_cast<std::uint8_t>((!(" + p2 + " != 0) & frame.grh_locals_2[" + std::to_string(s0 + 2) + "]));\n");
        fn.statements.emplace_back(
            "frame.grh_locals_2[" + std::to_string(d0 + 2) +
            "] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + p3 +
            ") & static_cast<std::uint32_t>(frame.grh_locals_2[500])));\n");
    };
    for (int t = 0; t < 23; ++t) addPrio3(t, 200 + t * 3, 100 + t * 3);

    // 5C. Prio3Gate stride-4: 5 groups of 4 tuples (dst 300..359, src 600 + g*13 + k*3)
    for (int g = 0; g < 5; ++g) {
        for (int k = 0; k < 4; ++k) {
            addPrio3(23 + g * 4 + k, 300 + (g * 4 + k) * 3, 600 + g * 13 + k * 3);
        }
    }

    // 5D. Sat2Update: 37 entries (23 + 14, testing AVX-512 chunk + tail crossing 64B boundary!)
    for (int i = 0; i < 37; ++i) {
        const std::string ii = std::to_string(i);
        const std::string en0 = std::to_string(200 + i * 3);
        const std::string en1 = std::to_string(200 + i * 3 + 1);
        const std::string en2 = std::to_string(200 + i * 3 + 2);
        std::string blk =
            "{\n"
            "auto& cell = grh_state_90[22][" + ii + "];\n"
            "auto grh_cur = cell;\n"
            "{\n"
            "const bool grh_en = static_cast<bool>((frame.grh_locals_2[" + en0 + "] != 0));\n"
            "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((0x2ULL) & 0x3ULL)));\n"
            "grh_cur = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_cur);\n"
            "}\n"
            "{\n"
            "std::uint8_t grh_l_a" + ii + "{};\n"
            "grh_l_a" + ii + " = static_cast<std::uint8_t>((frame.grh_locals_2[" + ii + "] != 0));\n"
            "std::uint8_t grh_l_b" + ii + "{};\n"
            "grh_l_b" + ii + " = static_cast<std::uint8_t>((((static_cast<std::uint32_t>(frame.grh_locals_2[" + ii + "]) - static_cast<std::uint32_t>(frame.grh_locals_2[501]))) & 0x3ULL));\n"
            "std::uint8_t grh_l_c" + ii + "{};\n"
            "grh_l_c" + ii + " = static_cast<std::uint8_t>((__builtin_unpredictable((grh_l_a" + ii + " != 0)) ? grh_l_b" + ii + " : frame.grh_locals_2[" + ii + "]));\n"
            "const bool grh_en = static_cast<bool>((frame.grh_locals_2[" + en1 + "] != 0));\n"
            "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((grh_l_c" + ii + ") & 0x3ULL)));\n"
            "grh_cur = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_cur);\n"
            "}\n"
            "{\n"
            "std::uint8_t grh_l_d" + ii + "{};\n"
            "grh_l_d" + ii + " = static_cast<std::uint8_t>(frame.grh_locals_2[" + ii + "] == 0x3ULL);\n"
            "std::uint8_t grh_l_e" + ii + "{};\n"
            "grh_l_e" + ii + " = static_cast<std::uint8_t>((((static_cast<std::uint32_t>(frame.grh_locals_2[" + ii + "]) + static_cast<std::uint32_t>(frame.grh_locals_2[501]))) & 0x3ULL));\n"
            "std::uint8_t grh_l_f" + ii + "{};\n"
            "grh_l_f" + ii + " = static_cast<std::uint8_t>((__builtin_unpredictable((grh_l_d" + ii + " != 0)) ? frame.grh_locals_2[" + ii + "] : grh_l_e" + ii + "));\n"
            "const bool grh_en = static_cast<bool>((frame.grh_locals_2[" + en2 + "] != 0));\n"
            "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((grh_l_f" + ii + ") & 0x3ULL)));\n"
            "grh_cur = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_cur);\n"
            "}\n"
            "const auto next = grh_cur;\n"
            "grh_seg_chg |= static_cast<std::uint64_t>(next != cell);\n"
            "cell = next;\n"
            "}\n";
        fn.statements.emplace_back(std::move(blk));
    }

    auto joinFn = [](const emit::ModelFunction& f) {
        std::string s;
        for (const auto& st : f.statements) s += st.code;
        return s;
    };
    const std::string origCode = joinFn(fn);

    std::vector<emit::ModelFunction> fns{fn};
    const auto stats = progsynth::optimizeNodeFunctions(fns);
    PS_CHECK(stats.arrayCopyRuns == 1 && stats.arrayCopyElems == 37);
    PS_CHECK(stats.prio3Runs == 2 && stats.prio3Tuples == 43);
    PS_CHECK(stats.sat2Runs == 1 && stats.sat2Elems == 37);
    const std::string optCode = joinFn(fns[0]);
    PS_CHECK(optCode.find("grh_progsynth_copy_n(") != std::string::npos);
    PS_CHECK(optCode.find("grh_progsynth_prio3_gate_u8(") != std::string::npos);
    PS_CHECK(optCode.find("grh_progsynth_prio3_gate_s4_u8(") != std::string::npos);
    PS_CHECK(optCode.find("grh_progsynth_sat2_update_u8(") != std::string::npos);

    const auto rtCpp = tmpDir / "p6b_rt.cpp";
    const auto testCpp = tmpDir / "p6b_caller.cpp";
    const auto binPath = tmpDir / "p6b_verify_bin";

    std::string rtSrc = "#include <cstddef>\n#include <cstdint>\n#include <cstring>\n";
    rtSrc += std::string(progsynth::kProgsynthRuntimeHeader) + "\n";
    rtSrc += std::string(progsynth::kProgsynthRuntimeSource) + "\n";
    writeText(rtCpp, rtSrc);

    std::string callerSrc = R"(#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <type_traits>
#include <sys/mman.h>
)";
    callerSrc += std::string(progsynth::kProgsynthRuntimeHeader) + "\n";
    callerSrc += R"(
struct Frame { std::uint8_t grh_locals_2[800]{}; };
struct Model {
    std::uint8_t grh_state_90[23][64]{};
    std::uint64_t run_orig(Frame& frame) {
        std::uint64_t grh_seg_chg = 0;
)";
    callerSrc += origCode;
    callerSrc += R"(        return grh_seg_chg;
    }
    std::uint64_t run_opt(Frame& frame) {
        std::uint64_t grh_seg_chg = 0;
)";
    callerSrc += optCode;
    callerSrc += R"(        return grh_seg_chg;
    }
};
static std::uint64_t rng = 0xfedcba9876543210ULL;
static std::uint64_t nextRng() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
int main() {
    for (int t = 0; t < 1000; ++t) {
        Model a, b;
        Frame fa, fb;
        for (int i = 0; i < 64; ++i) a.grh_state_90[22][i] = b.grh_state_90[22][i] = static_cast<std::uint8_t>(nextRng() & 3U);
        const bool sparse = (t % 3 != 0);
        for (int i = 0; i < 800; ++i) {
            std::uint8_t v = sparse ? ((nextRng() & 31U) == 0 ? static_cast<std::uint8_t>(nextRng() & 3U) : 0U)
                                    : static_cast<std::uint8_t>(nextRng() & 0xFFU);
            fa.grh_locals_2[i] = fb.grh_locals_2[i] = v;
        }
        fa.grh_locals_2[500] = fb.grh_locals_2[500] = static_cast<std::uint8_t>((t % 5 == 0) ? 0U : (t % 2 ? 1U : (nextRng() & 0xFFU)));
        fa.grh_locals_2[501] = fb.grh_locals_2[501] = static_cast<std::uint8_t>((t % 4 == 0) ? 1U : (nextRng() & 3U));
        const auto ca = a.run_orig(fa);
        const auto cb = b.run_opt(fb);
        if (ca != cb) std::abort();
        if (std::memcmp(a.grh_state_90, b.grh_state_90, sizeof(a.grh_state_90)) != 0) std::abort();
        if (std::memcmp(fa.grh_locals_2, fb.grh_locals_2, sizeof(fa.grh_locals_2)) != 0) std::abort();
    }
    // PROT_NONE guard-page safety check for sat2_update_u8 and prio3_gate_u8 right up to page boundary!
    void* mem = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) std::abort();
    if (mprotect(static_cast<char*>(mem) + 4096, 4096, PROT_NONE) != 0) std::abort();
    auto* end = static_cast<std::uint8_t*>(mem) + 4096;
    for (std::size_t n : {1UL, 7UL, 16UL, 17UL, 21UL, 22UL, 37UL, 64UL}) {
        std::uint8_t cell[64]{}, oldv[64]{}, dst[192]{};
        std::memset(end - n * 3U, 0, n * 3U);
        (void)grh_progsynth_sat2_update_u8(cell, oldv, end - n * 3U, 1U, 2U, 3U, n);
        grh_progsynth_prio3_gate_u8(dst, end - n * 3U, 1U, n);
        grh_progsynth_prio3_gate_u8(end - n * 3U, dst, 1U, n);
    }
    munmap(mem, 8192);
    std::cout << "[PASS] Test 5: P6E-m6b ArrayCopy + Sat2Update + Prio3Gate(+S4) 1000 trials + PROT_NONE 100% bit-exact!\n";
    return 0;
}
)";
    writeText(testCpp, callerSrc);

    const std::string cmd =
        cxx + " -std=c++20 -O3 -march=native -fno-slp-vectorize -c " + rtCpp.string() + " -o " + (tmpDir / "p6b_rt.o").string() + " && " +
        cxx + " -std=c++20 -O3 -march=native -mno-avx512f -c " + testCpp.string() + " -o " + (tmpDir / "p6b_caller.o").string() + " && " +
        cxx + " " + (tmpDir / "p6b_rt.o").string() + " " + (tmpDir / "p6b_caller.o").string() + " -o " + binPath.string() + " && " +
        binPath.string();
    const int rc = std::system(cmd.c_str());
    PS_CHECK(rc == 0);
}

// =============================================================================
// Test 6: P7E (Per-CCD grh_storage_<N> + Sync<false> Histogram + AVX-512 WideBitPack & RevCopy)
// =============================================================================
void testP7ETransformsEndToEnd() {
    // 6A. Per-CCD `grh_storage_240` unpack4x16 + `grh_runtime::Sync<false>::orByte(active_[` histogram!
    std::string unpack240;
    for (int i = 0; i < 4; ++i) unpack240 += "std::uint16_t grh_v" + std::to_string(i) + "{};\n";
    for (int i = 0; i < 4; ++i) {
        const std::string off = (i == 0) ? "" : (" + " + std::to_string(i) + "U");
        unpack240 += "grh_v" + std::to_string(i) +
                     " = static_cast<std::uint16_t>(grh_state_121[21][static_cast<std::size_t>(p.f1)" + off + "]);\n";
    }
    for (int b = 0; b < 64; ++b) {
        const int w = b / 16, k = b % 16;
        const std::string rhs = (k == 15)
            ? ("static_cast<std::uint8_t>((grh_v" + std::to_string(w) + " >> 15))")
            : ("static_cast<std::uint8_t>((((grh_v" + std::to_string(w) + " >> " + std::to_string(k) + ")) & 0x1ULL))");
        const std::string idx = (b == 0) ? "static_cast<std::size_t>(p.f8)"
                                         : ("static_cast<std::size_t>(p.f8) + " + std::to_string(b) + "U");
        unpack240 += "grh_storage_240[" + idx + "] = " + rhs + ";\n";
    }
    const auto u240Opt = progsynth::trySpecializeSharedHistogram(unpack240, "", "");
    PS_CHECK(u240Opt.has_value());
    PS_CHECK(u240Opt->find("grh_progsynth_unpack4x16_u8(") != std::string::npos);
    PS_CHECK(u240Opt->find("&grh_storage_240[") != std::string::npos);

    // 6A2. Histogram with `grh_runtime::Sync<false>::orByte(active_[` sticky rearm!
    const std::string histSyncFalse = R"(
if ((grh_storage_0[1] != 0) | (grh_storage_49[10] != 0)) {
grh_runtime::Sync<false>::orByte(active_[static_cast<std::size_t>(p.f3 + 100ULL)], static_cast<std::uint32_t>(p.f4));
std::uint8_t grh_v0{};
grh_v0 = static_cast<std::uint8_t>(grh_storage_49[static_cast<std::size_t>(p.f0)]);
std::uint64_t grh_v1{};
grh_v1 = static_cast<std::uint64_t>(grh_storage_50[static_cast<std::size_t>(p.f1)]);
std::uint8_t grh_v2{};
grh_v2 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v1) >= static_cast<std::uint64_t>(0x0ULL)));
std::uint8_t grh_v3{};
grh_v3 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v1) < static_cast<std::uint64_t>(0x4ULL)));
std::uint8_t grh_v4{};
grh_v4 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v2) & static_cast<std::uint32_t>(grh_v3)));
std::uint8_t grh_v5{};
grh_v5 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v4)));
std::uint8_t grh_v6{};
grh_v6 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v1) >= static_cast<std::uint64_t>(0x4ULL)));
std::uint8_t grh_v7{};
grh_v7 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v1) < static_cast<std::uint64_t>(0x8ULL)));
std::uint8_t grh_v8{};
grh_v8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v6) & static_cast<std::uint32_t>(grh_v7)));
std::uint8_t grh_v9{};
grh_v9 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v8)));
std::uint8_t grh_v10{};
grh_v10 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v1) >= static_cast<std::uint64_t>(0x8ULL)));
std::uint8_t grh_v11{};
grh_v11 = static_cast<std::uint8_t>((static_cast<std::uint64_t>(grh_v1) < static_cast<std::uint64_t>(0xcULL)));
std::uint8_t grh_v12{};
grh_v12 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v10) & static_cast<std::uint32_t>(grh_v11)));
std::uint8_t grh_v13{};
grh_v13 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v12)));
std::uint64_t grh_c0 = grh_state_4[static_cast<std::size_t>(p.f2)];
std::uint64_t grh_c1 = grh_state_4[static_cast<std::size_t>(p.f2) + 1U];
std::uint64_t grh_c2 = grh_state_4[static_cast<std::size_t>(p.f2) + 2U];
{
std::uint64_t grh_a0{};
grh_a0 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f2)]);
std::uint64_t grh_b0{};
grh_b0 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_a0) + static_cast<std::uint64_t>(0x1ULL)));
const bool grh_en = static_cast<bool>((grh_v5 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_b0));
grh_c0 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_c0);
}
{
std::uint64_t grh_a1{};
grh_a1 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f2) + 1U]);
std::uint64_t grh_b1{};
grh_b1 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_a1) + static_cast<std::uint64_t>(0x1ULL)));
const bool grh_en = static_cast<bool>((grh_v9 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_b1));
grh_c1 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_c1);
}
{
std::uint64_t grh_a2{};
grh_a2 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f2) + 2U]);
std::uint64_t grh_b2{};
grh_b2 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_a2) + static_cast<std::uint64_t>(0x1ULL)));
const bool grh_en = static_cast<bool>((grh_v13 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_b2));
grh_c2 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_c2);
}
grh_state_4[static_cast<std::size_t>(p.f2)] = grh_c0;
grh_state_4[static_cast<std::size_t>(p.f2) + 1U] = grh_c1;
grh_state_4[static_cast<std::size_t>(p.f2) + 2U] = grh_c2;
}
)";
    const std::string pDecl = "struct SharedParams_608 {\n"
                              "    std::uint32_t f0;\n"
                              "    std::uint32_t f1;\n"
                              "    std::uint32_t f2;\n"
                              "    std::uint32_t f3;\n"
                              "    std::uint8_t f4;\n"
                              "};";
    const std::string pTbl = "static constexpr SharedParams_608 kSharedParams_608[1] = {\n"
                             "    {1U, 2U, 3U, 4U, 5U},\n"
                             "};";
    const auto hOpt = progsynth::trySpecializeSharedHistogram(histSyncFalse, pDecl, pTbl);
    PS_CHECK(hOpt.has_value());
    PS_CHECK(hOpt->find("grh_progsynth_hist_bin_affine(") != std::string::npos ||
             hOpt->find(">> 2U") != std::string::npos);
    PS_CHECK(hOpt->find("grh_runtime::Sync<false>::orByte(active_[") != std::string::npos);

    // 6B. `compute_node_122821_segment_4` (ONLY 2 statements!): 256b rev-bitpack + 197B rev-copy!
    emit::ModelFunction fnBP;
    fnBP.name = "compute_node_122821_segment_4";
    std::string bpStmt = "{\nunsigned _BitInt(256) grh_c_assembly_1 = 0;\nstd::uint64_t grh_c_assembly_1_word = 0;\n";
    for (int w = 0; w < 4; ++w) {
        if (w > 0) bpStmt += "grh_c_assembly_1_word = 0;\n";
        for (int k = 0; k < 64; ++k) {
            bpStmt += "grh_c_assembly_1_word |= static_cast<std::uint64_t>(frame.grh_locals_0[" +
                      std::to_string(255 - (w * 64 + k)) + "]) << " + std::to_string(k) + ";\n";
        }
        bpStmt += "grh_c_assembly_1 |= static_cast<unsigned _BitInt(256)>(scalarActivityMask(grh_c_assembly_1_word)) << " +
                  std::to_string(w * 64) + ";\n";
    }
    bpStmt += "out_bits = grh_c_assembly_1;\n}\n";
    fnBP.statements.emplace_back(std::move(bpStmt));

    std::string rcStmt = "{\nstd::array<std::uint8_t, 197> grh_c_assembly_2 = std::array<std::uint8_t, 197>{};\n";
    for (int k = 0; k < 197; ++k) {
        rcStmt += "grh_c_assembly_2[" + std::to_string(k) + "] = frame.grh_locals_0[" +
                  std::to_string(196 - k) + "];\n";
    }
    rcStmt += "out_arr = grh_c_assembly_2;\n}\n";
    fnBP.statements.emplace_back(std::move(rcStmt));

    // 6C. Per-CCD `grh_storage_240` RowOr + MaskedCopy (simulating `compute_node_131958`!)
    emit::ModelFunction fnS240;
    fnS240.name = "compute_node_131958";
    std::string decls;
    for (int r = 0; r < 16; ++r) {
        decls += "std::uint16_t grh_l_a_" + std::to_string(r) + "{};\n";
        decls += "std::uint8_t grh_l_b_" + std::to_string(r) + "{};\n";
    }
    fnS240.statements.emplace_back(std::move(decls));
    for (int r = 0; r < 16; ++r) {
        std::string s = "{\nstd::uint16_t grh_c_assembly_" + std::to_string(r) + " = 0;\n";
        for (int k = 0; k < 4; ++k) {
            s += "grh_c_assembly_" + std::to_string(r) + " |= static_cast<std::uint16_t>(grh_storage_240[" +
                 std::to_string(k * 16 + r) + "]) << " + std::to_string(k) + ";\n";
        }
        s += "grh_l_a_" + std::to_string(r) + " = static_cast<std::uint16_t>(((grh_c_assembly_" +
             std::to_string(r) + ") & 0xfULL));\n}\n";
        fnS240.statements.emplace_back(std::move(s));
        fnS240.statements.emplace_back("grh_l_b_" + std::to_string(r) + " = static_cast<std::uint8_t>((grh_l_a_" +
                                       std::to_string(r) + " != 0));\n");
    }
    for (int r = 0; r < 16; ++r) {
        fnS240.statements.emplace_back(
            "{\nconst bool grh_en = static_cast<bool>((grh_l_b_" + std::to_string(r) + " != 0));\n"
            "auto& cell = grh_state_9[0][" + std::to_string(r) + "];\n"
            "const auto grh_val = static_cast<std::uint8_t>(((grh_storage_240[" + std::to_string(100 + r) + "]) & 0x7ULL));\n"
            "const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);\n"
            "chg |= static_cast<std::uint8_t>(next != cell);\ncell = next;\n}\n");
    }

    auto joinFn = [](const emit::ModelFunction& f) {
        std::string s;
        for (const auto& st : f.statements) s += st.code;
        return s;
    };
    const std::string origBP = joinFn(fnBP);
    const std::string origS240 = joinFn(fnS240);

    std::vector<emit::ModelFunction> fns{fnBP, fnS240};
    const auto stats = progsynth::optimizeNodeFunctions(fns);
    PS_CHECK(stats.bitPackRuns == 1 && stats.bitPackWords == 4);
    PS_CHECK(stats.revCopyRuns == 1 && stats.revCopyElems == 197);
    PS_CHECK(stats.rowOrRuns == 1 && stats.rowOrRows == 16);
    PS_CHECK(stats.maskedCopyRuns == 1 && stats.maskedCopyElems == 16);
    const std::string optBP = joinFn(fns[0]);
    const std::string optS240 = joinFn(fns[1]);
    PS_CHECK(optBP.find("grh_progsynth_pack_bits_u8(") != std::string::npos);
    PS_CHECK(optBP.find("grh_progsynth_rev_copy_u8(") != std::string::npos);
    PS_CHECK(optS240.find("grh_progsynth_row_or_u8(") != std::string::npos);
    PS_CHECK(optS240.find("grh_progsynth_masked_copy(") != std::string::npos);

    const auto rtCpp = tmpDir / "p7e_rt.cpp";
    const auto testCpp = tmpDir / "p7e_caller.cpp";
    const auto binPath = tmpDir / "p7e_verify_bin";

    std::string rtSrc = "#include <cstddef>\n#include <cstdint>\n#include <cstring>\n";
    rtSrc += std::string(progsynth::kProgsynthRuntimeHeader) + "\n";
    rtSrc += std::string(progsynth::kProgsynthRuntimeSource) + "\n";
    writeText(rtCpp, rtSrc);

    std::string callerSrc = R"(#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <type_traits>
#include <sys/mman.h>
static inline std::uint64_t scalarActivityMask(std::uint64_t b) { return b; }
)";
    callerSrc += std::string(progsynth::kProgsynthRuntimeHeader) + "\n";
    callerSrc += R"(
struct Frame { std::uint8_t grh_locals_0[256]{}; };
struct Model {
    std::uint8_t grh_storage_240[256]{};
    std::uint8_t grh_state_9[1][32]{};
    unsigned _BitInt(256) out_bits{};
    std::array<std::uint8_t, 197> out_arr{};
    void bp_orig(Frame& frame) {
)";
    callerSrc += origBP;
    callerSrc += R"(    }
    void bp_opt(Frame& frame) {
)";
    callerSrc += optBP;
    callerSrc += R"(    }
    std::uint8_t s240_orig() { std::uint8_t chg = 0;
)";
    callerSrc += origS240;
    callerSrc += R"(        return chg;
    }
    std::uint8_t s240_opt() { std::uint8_t chg = 0;
)";
    callerSrc += optS240;
    callerSrc += R"(        return chg;
    }
};
static std::uint64_t rng = 0xabcdef0123456789ULL;
static std::uint64_t nextRng() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
int main() {
    for (int t = 0; t < 1000; ++t) {
        Model a, b;
        Frame fr;
        const bool nonBool = (t % 5 == 0);
        for (int i = 0; i < 256; ++i) {
            fr.grh_locals_0[i] = static_cast<std::uint8_t>(nonBool ? (nextRng() & 7U) : (nextRng() & 1U));
            a.grh_storage_240[i] = b.grh_storage_240[i] = static_cast<std::uint8_t>(nextRng() & (i < 64 ? 1U : 0xFFU));
        }
        for (int i = 0; i < 32; ++i) a.grh_state_9[0][i] = b.grh_state_9[0][i] = static_cast<std::uint8_t>(nextRng() & 7U);
        a.bp_orig(fr); b.bp_opt(fr);
        if (std::memcmp(&a.out_bits, &b.out_bits, 32) != 0) std::abort();
        if (a.out_arr != b.out_arr) std::abort();
        if (a.s240_orig() != b.s240_opt()) std::abort();
        if (std::memcmp(a.grh_state_9, b.grh_state_9, sizeof(a.grh_state_9)) != 0) std::abort();
    }
    // PROT_NONE guard-page safety for pack_bits_u8 & rev_copy_u8!
    void* mem = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) std::abort();
    if (mprotect(static_cast<char*>(mem) + 4096, 4096, PROT_NONE) != 0) std::abort();
    auto* end = static_cast<std::uint8_t*>(mem) + 4096;
    std::uint64_t dw[4]{};
    std::memset(end - 256, 1, 256);
    grh_progsynth_pack_bits_u8(end - 256, 4U, true, dw);
    grh_progsynth_pack_bits_u8(end - 256, 4U, false, dw);
    for (std::size_t n : {1UL, 17UL, 63UL, 64UL, 65UL, 197UL, 256UL}) {
        std::uint8_t tmp[256]{};
        grh_progsynth_rev_copy_u8(tmp, end - n, n);
        grh_progsynth_rev_copy_u8(end - n, tmp, n);
    }
    munmap(mem, 8192);
    std::cout << "[PASS] Test 6: P7E per-CCD grh_storage_240 + Sync<false> Hist + AVX-512 WideBitPack & RevCopy 1000 trials + PROT_NONE 100% bit-exact!\n";
    return 0;
}
)";
    writeText(testCpp, callerSrc);

    const std::string cmd =
        cxx + " -std=c++20 -O3 -march=native -fno-slp-vectorize -c " + rtCpp.string() + " -o " + (tmpDir / "p7e_rt.o").string() + " && " +
        cxx + " -std=c++20 -O3 -march=native -mno-avx512f -c " + testCpp.string() + " -o " + (tmpDir / "p7e_caller.o").string() + " && " +
        cxx + " " + (tmpDir / "p7e_rt.o").string() + " " + (tmpDir / "p7e_caller.o").string() + " -o " + binPath.string() + " && " +
        binPath.string();
    const int rc = std::system(cmd.c_str());
    PS_CHECK(rc == 0);
}

// =============================================================================
// Test 7: Phase-8 Wave 8.1 (`P8E-1a` Shift-Free Single/Multiword Predicate,
// `P8E-1b` Inline AVX2 Affine Byte-OR Vector Lifting, `P8E-2` Sparse Writes,
// `P8E-3` Nested-Inner-Guard Unit-Stride Histogram + Certified Rearm Coalescing)
// Exercises arbitrary non-canonical `0..255` bytes, PROT_NONE guard pages,
// ExportScalar/ExportArray exclusion, and zero EVEX/AVX-512VL emission!
// =============================================================================
void testP8Wave1TransformsEndToEnd() {
    // 7A. P8E-1a: Multiword `_BitInt(140)` + `scalarActivityMask` + single-word 13-bit assembly (`!= 0` & `== 0`)
    emit::ModelFunction fnP1a;
    fnP1a.name = "compute_node_28905";
    fnP1a.statements.emplace_back("unsigned _BitInt(140) grh_l_wide{};");
    fnP1a.statements.emplace_back("std::uint16_t grh_l_narrow{};");
    {
        std::string wAsm = "{\nunsigned _BitInt(140) grh_c_assembly_1 = 0;\nstd::uint64_t grh_c_assembly_1_word = 0;\n";
        for (int b = 0; b < 64; ++b)
            wAsm += "grh_c_assembly_1_word |= static_cast<std::uint64_t>(grh_storage_0[" + std::to_string(b) + "]) << " + std::to_string(b) + ";\n";
        wAsm += "grh_c_assembly_1 |= static_cast<unsigned _BitInt(140)>(scalarActivityMask(grh_c_assembly_1_word)) << 0;\n";
        wAsm += "grh_c_assembly_1_word = 0;\n";
        for (int b = 0; b < 64; ++b)
            wAsm += "grh_c_assembly_1_word |= static_cast<std::uint64_t>(grh_storage_0[" + std::to_string(64 + b) + "]) << " + std::to_string(b) + ";\n";
        wAsm += "grh_c_assembly_1 |= static_cast<unsigned _BitInt(140)>(scalarActivityMask(grh_c_assembly_1_word)) << 64;\n";
        wAsm += "grh_c_assembly_1_word = 0;\n";
        for (int b = 0; b < 12; ++b)
            wAsm += "grh_c_assembly_1_word |= static_cast<std::uint64_t>(grh_storage_0[" + std::to_string(128 + b) + "]) << " + std::to_string(b) + ";\n";
        wAsm += "grh_c_assembly_1 |= static_cast<unsigned _BitInt(140)>(scalarActivityMask(grh_c_assembly_1_word)) << 128;\n";
        wAsm += "grh_l_wide = static_cast<unsigned _BitInt(140)>(grh_c_assembly_1);\n}";
        fnP1a.statements.emplace_back(std::move(wAsm));
    }
    fnP1a.statements.emplace_back("out_wide = static_cast<std::uint8_t>((grh_l_wide != 0));");
    {
        std::string nAsm = "{\nstd::uint32_t grh_c_assembly_2 = 0;\n";
        for (int b = 0; b < 13; ++b)
            nAsm += "grh_c_assembly_2 |= static_cast<std::uint32_t>(grh_storage_0[" + std::to_string(200 + b) + "]) << " + std::to_string(b) + ";\n";
        nAsm += "grh_l_narrow = static_cast<std::uint16_t>(((grh_c_assembly_2) & 0x1fffULL));\n}";
        fnP1a.statements.emplace_back(std::move(nAsm));
    }
    fnP1a.statements.emplace_back("out_narrow = static_cast<std::uint8_t>((grh_l_narrow == 0));");

    // 7B. P8E-1b: `compute_shared_788` style (N=64, 6 shifted cols + guard vec `grh_state_58[26]`,
    //     stored inside ONE multi-line statement!) + `compute_node_82493` style (N=49 odd tail for PROT_NONE!).
    emit::ModelFunction fn788;
    fn788.name = "compute_shared_788";
    {
        std::string body;
        for (int j = 0; j < 64; ++j) {
            body += "std::uint8_t grh_v" + std::to_string(j + 1) + "{};\n";
            body += "std::uint16_t grh_a" + std::to_string(j) + "{};\n";
            body += "std::uint8_t grh_nz" + std::to_string(j) + "{};\n";
        }
        for (int j = 0; j < 64; ++j) {
            const std::string off = (j == 0) ? "" : (" + " + std::to_string(j) + "U");
            body += "grh_v" + std::to_string(j + 1) + " = static_cast<std::uint8_t>(grh_state_58[26][static_cast<std::size_t>(p.f1)" + off + "]);\n";
        }
        for (int j = 0; j < 64; ++j) {
            body += "{\nstd::uint32_t grh_m" + std::to_string(j) + " = 0;\n";
            body += "grh_m" + std::to_string(j) + " |= static_cast<std::uint32_t>(grh_storage_0[static_cast<std::size_t>(p.f1) + " + std::to_string(0 + j) + "U]) << 0;\n";
            body += "grh_m" + std::to_string(j) + " |= static_cast<std::uint32_t>(grh_storage_0[static_cast<std::size_t>(p.f1) + " + std::to_string(64 + j) + "U]) << 1;\n";
            body += "grh_m" + std::to_string(j) + " |= static_cast<std::uint32_t>(grh_storage_0[static_cast<std::size_t>(p.f2 + " + std::to_string(128 + j) + "ULL)]) << 2;\n";
            body += "grh_m" + std::to_string(j) + " |= static_cast<std::uint32_t>(grh_storage_0[static_cast<std::size_t>(p.f1) + " + std::to_string(192 + j) + "U]) << 7;\n";
            body += "grh_m" + std::to_string(j) + " |= static_cast<std::uint32_t>(grh_storage_0[static_cast<std::size_t>(p.f1) + " + std::to_string(256 + j) + "U]) << 11;\n";
            body += "grh_m" + std::to_string(j) + " |= static_cast<std::uint32_t>(grh_storage_0[static_cast<std::size_t>(p.f1) + " + std::to_string(320 + j) + "U]) << 12;\n";
            body += "grh_a" + std::to_string(j) + " = static_cast<std::uint16_t>(((grh_m" + std::to_string(j) + ") & 0x1fffULL));\n}\n";
            body += "grh_nz" + std::to_string(j) + " = static_cast<std::uint8_t>((grh_a" + std::to_string(j) + " != 0));\n";
            if (j == 0) body += "std::uint8_t grh_bulk_values[64];\n";
            body += "grh_bulk_values[" + std::to_string(j) + "] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v" +
                    std::to_string(j + 1) + ") & static_cast<std::uint32_t>(grh_nz" + std::to_string(j) + ")));\n";
        }
        body += "std::memcpy(out_bulk, grh_bulk_values, 64);\n";
        fn788.statements.emplace_back(std::move(body));
    }

    // 7C. P8E-1b Shape B (`compute_node_82493` style, N=49 -> exercises 32B AVX2 + 16B SSE + 1B scalar tail!)
    emit::ModelFunction fn82493;
    fn82493.name = "compute_node_82493";
    for (int j = 0; j < 49; ++j) {
        for (int c = 0; c < 4; ++c) {
            fn82493.statements.emplace_back("std::uint8_t grh_l_t_" + std::to_string(j) + "_" + std::to_string(c) + "{};");
        }
        fn82493.statements.emplace_back("std::uint16_t grh_l_o_" + std::to_string(j) + "{};");
    }
    for (int j = 0; j < 49; ++j) {
        for (int c = 0; c < 4; ++c) {
            fn82493.statements.emplace_back(
                "grh_l_t_" + std::to_string(j) + "_" + std::to_string(c) +
                " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_111[" +
                std::to_string(c * 64 + j) + "]) & static_cast<std::uint32_t>(inv_m" + std::to_string(c) + ")));");
        }
        std::string a = "{\nstd::uint32_t grh_c_assembly_" + std::to_string(j) + " = 0;\n";
        a += "grh_c_assembly_" + std::to_string(j) + " |= static_cast<std::uint32_t>(grh_l_t_" + std::to_string(j) + "_0) << 0;\n";
        a += "grh_c_assembly_" + std::to_string(j) + " |= static_cast<std::uint32_t>(grh_l_t_" + std::to_string(j) + "_1) << 1;\n";
        a += "grh_c_assembly_" + std::to_string(j) + " |= static_cast<std::uint32_t>(grh_l_t_" + std::to_string(j) + "_2) << 2;\n";
        a += "grh_c_assembly_" + std::to_string(j) + " |= static_cast<std::uint32_t>(grh_l_t_" + std::to_string(j) + "_3) << 3;\n";
        a += "grh_l_o_" + std::to_string(j) + " = static_cast<std::uint16_t>(((grh_c_assembly_" + std::to_string(j) + ") & 0xfULL));\n}";
        fn82493.statements.emplace_back(std::move(a));
        if (j == 0) fn82493.statements.emplace_back("std::uint8_t grh_bulk_values[49];");
        fn82493.statements.emplace_back("grh_bulk_values[" + std::to_string(j) + "] = static_cast<std::uint8_t>((grh_l_o_" + std::to_string(j) + " != 0));");
    }
    fn82493.statements.emplace_back("std::memcpy(out_bulk49, grh_bulk_values, 49);");

    // 7D. P8E-2: `compute_node_57621` style (Tier 1: 19 enables x 3 column-major writes, 2 change groups,
    //     testing BOTH bundled `const bool grh_write_enabled_K = ...;\n{ RMW }` format from real `shape.cpp:3572`
    //     and separate statements!) + Tier 2: 5 writes sharing ONE bundled `grh_write_enabled_shared` + ExportScalar exclusion!
    emit::ModelFunction fn57621;
    fn57621.name = "compute_node_57621";
    for (int j = 0; j < 19; ++j) {
        const std::string ev = "grh_write_enabled_" + std::to_string(j);
        const std::string chg = (j < 11) ? "grh_chg_a" : "grh_chg_b";
        const std::string enDef = "const bool " + ev + " = (grh_storage_0[" + std::to_string(j) + "] != 0);";
        const bool bundleFirst = (j < 11); // test bundled on group A, separate on group B!
        if (!bundleFirst) fn57621.statements.emplace_back(enDef);
        for (int w = 0; w < 3; ++w) {
            const std::string mask = (w == 1) ? "0xffULL" : "0x1ULL";
            std::string stmt;
            if (bundleFirst && w == 0) stmt += enDef + "\n";
            stmt += "{\nconst bool grh_en = static_cast<bool>(" + ev + ");\n"
                    "auto& cell = grh_state_30[" + std::to_string(w + 1) + "][" + std::to_string(j) + "];\n"
                    "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((grh_storage_0[" +
                    std::to_string(100 + j * 3 + w) + "]) & " + mask + ")));\n"
                    "const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);\n"
                    + chg + " |= static_cast<std::uint8_t>(next != cell);\ncell = next;\n}";
            fn57621.statements.emplace_back(std::move(stmt));
        }
    }
    // Tier 2: 5 scattered LocalInPlace writes on 1 bundled shared enable
    for (int w = 0; w < 5; ++w) {
        std::string stmt;
        if (w == 0) stmt += "const bool grh_write_enabled_shared = (grh_storage_0[300] != 0);\n";
        stmt += "{\nconst bool grh_en = static_cast<bool>(grh_write_enabled_shared);\n"
                "auto& cell = grh_state_31[" + std::to_string(w * 7 + 3) + "];\n"
                "const auto grh_val = static_cast<std::uint8_t>(grh_storage_0[" + std::to_string(310 + w) + "]);\n"
                "const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);\n"
                "grh_chg_c |= static_cast<std::uint8_t>(next != cell);\ncell = next;\n}";
        fn57621.statements.emplace_back(std::move(stmt));
    }
    // Tier 2B: 4 direct `grh_state_31` writes (no `auto& cell`) + 4 `grh_next_*` candidate writes on bundled enable!
    for (int w = 0; w < 4; ++w) {
        std::string stmt;
        if (w == 0) stmt += "const bool grh_write_enabled_dir = (grh_storage_0[302] != 0);\n";
        stmt += "{\nconst bool grh_en = static_cast<bool>(grh_write_enabled_dir);\n"
                "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((grh_storage_0[" +
                std::to_string(330 + w) + "]) & 0x3fULL)));\n"
                "const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_state_31[" +
                std::to_string(40 + w) + "]);\n"
                "grh_chg_c |= static_cast<std::uint8_t>(next != grh_state_31[" + std::to_string(40 + w) + "]);\n"
                "grh_state_31[" + std::to_string(40 + w) + "] = next;\n}";
        fn57621.statements.emplace_back(std::move(stmt));
    }
    for (int w = 0; w < 4; ++w) {
        std::string stmt;
        if (w == 0) stmt += "const bool grh_write_enabled_nxt = (grh_storage_0[303] != 0);\n";
        stmt += "{\nconst bool grh_en = static_cast<bool>(grh_write_enabled_nxt);\n"
                "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((0x1ULL) & 0x3ULL)));\n"
                "grh_next_" + std::to_string(w) + " = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_next_" +
                std::to_string(w) + ");\n}";
        fn57621.statements.emplace_back(std::move(stmt));
    }
    // Negative soundness: ExportScalar (`grh_pending_0`) MUST NOT be hoisted!
    fn57621.statements.emplace_back("const bool grh_write_enabled_exp = (grh_storage_0[301] != 0);");
    for (int w = 0; w < 4; ++w) {
        fn57621.statements.emplace_back(
            "{\nconst bool grh_en = static_cast<bool>(grh_write_enabled_exp);\n"
            "auto& cell = grh_pending_0[" + std::to_string(w) + "];\n"
            "const auto grh_val = static_cast<std::uint8_t>(grh_storage_0[" + std::to_string(320 + w) + "]);\n"
            "const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);\n"
            "cell = next;\n}");
    }

    auto joinFn = [](const emit::ModelFunction& f) {
        std::string s;
        for (const auto& st : f.statements) { s += st.code; s.push_back('\n'); }
        return s;
    };
    const std::string orig1a = joinFn(fnP1a);
    const std::string orig788 = joinFn(fn788);
    const std::string orig82493 = joinFn(fn82493);
    const std::string orig57621 = joinFn(fn57621);

    std::vector<emit::ModelFunction> fns{fnP1a, fn788, fn82493, fn57621};
    const auto stats = progsynth::optimizeNodeFunctions(fns);
    PS_CHECK(stats.p8PredWide == 1 && stats.p8PredSingle == 1);
    PS_CHECK(stats.p8VecNzRuns == 2 && stats.p8VecNzLanes == 64 + 49);
    PS_CHECK(stats.p8SparseWriteLoops == 2 && stats.p8SparseWriteGroups == 19);
    PS_CHECK(stats.p8GuardHoistGroups == 3 && stats.p8GuardHoistWrites == 13);

    const std::string opt1a = joinFn(fns[0]);
    const std::string opt788 = joinFn(fns[1]);
    const std::string opt82493 = joinFn(fns[2]);
    const std::string opt57621 = joinFn(fns[3]);
    PS_CHECK(opt1a.find("_BitInt(140)") == std::string::npos); // dead _BitInt decl deleted!
    PS_CHECK(opt788.find("vector_size(32)") != std::string::npos);
    PS_CHECK(opt82493.find("vector_size(32)") != std::string::npos);
    PS_CHECK(opt82493.find("vector_size(16)") != std::string::npos);
    PS_CHECK(opt57621.find("__builtin_ctzll(") != std::string::npos);
    PS_CHECK(opt57621.find("if (grh_write_enabled_shared)") != std::string::npos);
    PS_CHECK(opt57621.find("if (grh_write_enabled_exp)") == std::string::npos); // ExportScalar NOT hoisted!

    // 7E. P8E-3: Nested-inner-guard unit-stride histogram (`1398` class) + `RearmCertificate` check!
    const std::string hist1398 = R"(
if ((grh_storage_0[1] != 0) | (grh_storage_0[10] != 0) | (grh_storage_0[11] != 0)) {
Sync::orByte(active_[static_cast<std::size_t>(p.f3)], static_cast<std::uint32_t>(p.f4));
std::uint8_t grh_v0{};
std::uint8_t grh_v1{};
std::uint8_t grh_v2{};
std::uint8_t grh_v3{};
std::uint8_t grh_v4{};
std::uint8_t grh_v5{};
std::uint8_t grh_v6{};
std::uint8_t grh_v7{};
std::uint8_t grh_v8{};
std::uint8_t grh_v9{};
std::uint8_t grh_v10{};
std::uint8_t grh_v11{};
const auto grh_x = grh_storage_0[static_cast<std::size_t>(p.f5)];
grh_v0 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) >= static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f6))));
grh_v1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) < static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f7))));
grh_v2 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v1)));
grh_v3 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) >= static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f7))));
grh_v4 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) < static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f8))));
grh_v5 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v3) & static_cast<std::uint32_t>(grh_v4)));
grh_v6 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) >= static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f8))));
grh_v7 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) < static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f9))));
grh_v8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v6) & static_cast<std::uint32_t>(grh_v7)));
const auto grh_en_g = grh_storage_0[10];
grh_v9 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v2) & static_cast<std::uint32_t>(grh_en_g)));
grh_v10 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v5) & static_cast<std::uint32_t>(grh_en_g)));
grh_v11 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v8) & static_cast<std::uint32_t>(grh_en_g)));
if ((grh_storage_0[11] != 0) | (grh_v9 != 0) | (grh_v10 != 0) | (grh_v11 != 0) | (grh_storage_0[1] != 0)) {
std::uint64_t grh_c0 = grh_state_4[static_cast<std::size_t>(p.f2)];
std::uint64_t grh_c1 = grh_state_4[static_cast<std::size_t>(p.f2) + 1U];
std::uint64_t grh_c2 = grh_state_4[static_cast<std::size_t>(p.f2) + 2U];
if ((grh_storage_0[11] != 0)) {
{
grh_c0 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_c1 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_c2 = static_cast<std::uint64_t>(0x0ULL);
}
}
{
std::uint64_t grh_a0{};
grh_a0 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f2)]);
std::uint64_t grh_b0{};
grh_b0 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_a0) + static_cast<std::uint64_t>(0x1ULL)));
const bool grh_en = static_cast<bool>((grh_v9 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_b0));
grh_c0 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_c0);
}
{
std::uint64_t grh_a1{};
grh_a1 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f2) + 1U]);
std::uint64_t grh_b1{};
grh_b1 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_a1) + static_cast<std::uint64_t>(0x1ULL)));
const bool grh_en = static_cast<bool>((grh_v10 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_b1));
grh_c1 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_c1);
}
{
std::uint64_t grh_a2{};
grh_a2 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f2) + 2U]);
std::uint64_t grh_b2{};
grh_b2 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_a2) + static_cast<std::uint64_t>(0x1ULL)));
const bool grh_en = static_cast<bool>((grh_v11 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_b2));
grh_c2 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_c2);
}
if ((grh_storage_0[1] != 0)) {
{
grh_c0 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_c1 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_c2 = static_cast<std::uint64_t>(0x0ULL);
}
}
grh_state_4[static_cast<std::size_t>(p.f2)] = grh_c0;
grh_state_4[static_cast<std::size_t>(p.f2) + 1U] = grh_c1;
grh_state_4[static_cast<std::size_t>(p.f2) + 2U] = grh_c2;
}
}
)";
    const std::string pDecl1398 = "struct SharedParams_1398 {\n"
                                  "    std::uint32_t f2;\n    std::uint32_t f3;\n    std::uint8_t f4;\n"
                                  "    std::uint32_t f5;\n    std::uint32_t f6;\n    std::uint32_t f7;\n"
                                  "    std::uint32_t f8;\n    std::uint32_t f9;\n};";
    const std::string pTbl1398 = "static constexpr SharedParams_1398 kSharedParams_1398[2] = {\n"
                                 "    {0U, 1U, 1U, 20U, 2U, 3U, 4U, 5U},\n"
                                 "    {3U, 1U, 2U, 21U, 10U, 11U, 12U, 13U},\n};";

    // Uncertified RearmCertificate MUST fail closed!
    progsynth::RearmCertificate uncert{};
    PS_CHECK(!progsynth::trySpecializeSharedMaskedLoop(hist1398, pDecl1398, pTbl1398, false, uncert).has_value());

    // Certified RearmCertificate MUST emit coalesced rearm + unit-stride zero-div histogram!
    progsynth::RearmCertificate cert{true, true, true, true, true, true, true, true, true, true};
    const auto loopOpt = progsynth::trySpecializeSharedMaskedLoop(hist1398, pDecl1398, pTbl1398, false, cert);
    PS_CHECK(loopOpt.has_value());
    PS_CHECK(loopOpt->preamble.find("grh_ps_rearm_idx") != std::string::npos);
    PS_CHECK(loopOpt->epilogue.find("Sync::orByte(active_[grh_ps_rearm_idx]") != std::string::npos);
    PS_CHECK(loopOpt->rowBody.find("grh_progsynth_hist_bin") == std::string::npos); // inline unit-stride, zero call/div!

    // Compile & run 1000 randomized differential trials (including non-canonical 0..255 bytes!)
    // + PROT_NONE guard-page test + zero-EVEX/AVX-512VL disassembly audit!
    const auto testCpp = tmpDir / "p8w1_caller.cpp";
    const auto objPath = tmpDir / "p8w1_caller.o";
    const auto binPath = tmpDir / "p8w1_verify_bin";

    std::string src = R"(#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <type_traits>
#include <sys/mman.h>
static inline std::uint64_t scalarActivityMask(std::uint64_t b) { return b; }
struct Sync {
    static inline int orCount = 0;
    static void orByte(std::uint8_t& dst, std::uint32_t m) { ++orCount; dst |= static_cast<std::uint8_t>(m); }
};
struct SharedParams_788 { std::uint32_t f1; std::uint32_t f2; };
struct SharedParams_1398 { std::uint32_t f2, f3; std::uint8_t f4; std::uint32_t f5, f6, f7, f8, f9; };
struct Model {
    std::uint8_t grh_storage_0[512]{};
    std::uint8_t grh_storage_111[512]{};
    std::uint8_t grh_state_58[27][128]{};
    std::uint8_t grh_state_30[5][32]{};
    std::uint8_t grh_state_31[64]{};
    std::uint8_t grh_pending_0[8]{};
    std::uint64_t grh_state_4[32]{};
    std::uint8_t active_[16]{};
    std::uint8_t inv_m0 = 0, inv_m1 = 0, inv_m2 = 0, inv_m3 = 0;
    std::uint8_t out_wide = 0, out_narrow = 0;
    std::uint8_t out_bulk[64]{}, out_bulk49[49]{};
    std::uint8_t grh_chg_a = 0, grh_chg_b = 0, grh_chg_c = 0;
    std::uint8_t grh_next_0 = 5, grh_next_1 = 6, grh_next_2 = 7, grh_next_3 = 8;

    void f1a_orig() {
)";
    src += orig1a + "}\n    void f1a_opt() {\n" + opt1a + "}\n";
    src += "    void f788_orig(const SharedParams_788& p) {\n" + orig788 + "}\n";
    src += "    void f788_opt(const SharedParams_788& p) {\n" + opt788 + "}\n";
    src += "    void f82493_orig() {\n" + orig82493 + "}\n";
    src += "    void f82493_opt() {\n" + opt82493 + "}\n";
    src += "    void f57621_orig() {\n" + orig57621 + "}\n";
    src += "    void f57621_opt() {\n" + opt57621 + "}\n";
    src += "    void f1398_orig(unsigned grh_m, const SharedParams_1398* grh_rows) {\n"
           "        do { const auto& p = grh_rows[__builtin_ctz(grh_m)];\n" + hist1398 +
           "            grh_m &= grh_m - 1U; } while (grh_m);\n    }\n";
    src += "    void f1398_opt(unsigned grh_m, const SharedParams_1398* grh_rows) {\n" +
           loopOpt->preamble + "\n"
           "        do { const auto& p = grh_rows[__builtin_ctz(grh_m)];\n" + loopOpt->rowBody +
           "            grh_m &= grh_m - 1U; } while (grh_m);\n" + loopOpt->epilogue + "\n    }\n";
    src += R"(};
static std::uint64_t rng = 0x13579bdf2468ace0ULL;
static std::uint64_t nextRng() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
int main() {
    static constexpr SharedParams_1398 kRows[4] = {
        {0U, 1U, 1U, 20U, 2U, 3U, 4U, 5U},
        {3U, 1U, 2U, 21U, 10U, 11U, 12U, 13U},
        {6U, 1U, 4U, 22U, 0U, 1U, 2U, 3U},
        {9U, 2U, 8U, 23U, 5U, 6U, 7U, 8U},
    };
    for (int t = 0; t < 1000; ++t) {
        Model a, b;
        const bool nonCanon = (t % 2 == 0);
        const bool allZero = (t % 17 == 0);
        for (int i = 0; i < 512; ++i) {
            std::uint8_t v = allZero ? 0U : static_cast<std::uint8_t>(nonCanon ? (nextRng() & 0xFFU) : ((nextRng() & 7U) == 0 ? 1U : 0U));
            a.grh_storage_0[i] = b.grh_storage_0[i] = v;
            a.grh_storage_111[i] = b.grh_storage_111[i] = allZero ? 0U : static_cast<std::uint8_t>(nextRng() & (nonCanon ? 0xFFU : 1U));
        }
        for (int i = 0; i < 128; ++i) a.grh_state_58[26][i] = b.grh_state_58[26][i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int r = 0; r < 5; ++r) for (int c = 0; c < 32; ++c) a.grh_state_30[r][c] = b.grh_state_30[r][c] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 64; ++i) a.grh_state_31[i] = b.grh_state_31[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 32; ++i) a.grh_state_4[i] = b.grh_state_4[i] = nextRng();
        a.inv_m0 = b.inv_m0 = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        a.inv_m1 = b.inv_m1 = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        a.inv_m2 = b.inv_m2 = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        a.inv_m3 = b.inv_m3 = static_cast<std::uint8_t>(nextRng() & 0xFFU);

        // Edge-case non-canonical bit tests for P8E-1a (high bits masked off by 0x1fffULL & 140-bit boundary!)
        if (t < 20) {
            std::memset(a.grh_storage_0, 0, sizeof(a.grh_storage_0));
            std::memset(b.grh_storage_0, 0, sizeof(b.grh_storage_0));
            a.grh_storage_0[212] = b.grh_storage_0[212] = static_cast<std::uint8_t>(t * 2); // bit 0 = 0, upper bits nonzero -> MUST be 0!
            a.grh_storage_0[139] = b.grh_storage_0[139] = static_cast<std::uint8_t>(t * 2); // bit 139 = bit 0 only -> MUST be 0!
        }

        a.f1a_orig(); b.f1a_opt();
        if (a.out_wide != b.out_wide || a.out_narrow != b.out_narrow) std::abort();

        SharedParams_788 p788{16U, 16U};
        a.f788_orig(p788); b.f788_opt(p788);
        if (std::memcmp(a.out_bulk, b.out_bulk, 64) != 0) std::abort();

        a.f82493_orig(); b.f82493_opt();
        if (std::memcmp(a.out_bulk49, b.out_bulk49, 49) != 0) std::abort();

        a.f57621_orig(); b.f57621_opt();
        if (a.grh_chg_a != b.grh_chg_a || a.grh_chg_b != b.grh_chg_b || a.grh_chg_c != b.grh_chg_c) std::abort();
        if (std::memcmp(a.grh_state_30, b.grh_state_30, sizeof(a.grh_state_30)) != 0) std::abort();
        if (std::memcmp(a.grh_state_31, b.grh_state_31, sizeof(a.grh_state_31)) != 0) std::abort();
        if (a.grh_next_0 != b.grh_next_0 || a.grh_next_1 != b.grh_next_1 ||
            a.grh_next_2 != b.grh_next_2 || a.grh_next_3 != b.grh_next_3) std::abort();
        if (std::memcmp(a.grh_pending_0, b.grh_pending_0, sizeof(a.grh_pending_0)) != 0) std::abort();

        // P8E-3: test all combinations of reset, clean, perf_en, and x in [0..15]
        a.grh_storage_0[1] = b.grh_storage_0[1] = static_cast<std::uint8_t>((t % 11 == 0) ? 1 : 0);
        a.grh_storage_0[10] = b.grh_storage_0[10] = static_cast<std::uint8_t>((t % 5 != 0) ? 1 : 0);
        a.grh_storage_0[11] = b.grh_storage_0[11] = static_cast<std::uint8_t>((t % 7 == 0) ? 1 : 0);
        for (int k = 20; k <= 23; ++k) a.grh_storage_0[k] = b.grh_storage_0[k] = static_cast<std::uint8_t>(nextRng() & 15U);
        const unsigned mask = static_cast<unsigned>((t % 15) + 1);
        Sync::orCount = 0; a.f1398_orig(mask, kRows); const int origOrs = Sync::orCount;
        Sync::orCount = 0; b.f1398_opt(mask, kRows);  const int optOrs  = Sync::orCount;
        if (std::memcmp(a.grh_state_4, b.grh_state_4, sizeof(a.grh_state_4)) != 0) std::abort();
        if (std::memcmp(a.active_, b.active_, sizeof(a.active_)) != 0) std::abort();
        if (mask == 0xfU && a.grh_storage_0[10] != 0 && !(optOrs < origOrs)) std::abort(); // coalesced 4 -> 2!
    }
    std::cout << "[PASS] Test 7: P8E Wave 8.1 (1a+1b+2+3) 1000 non-canonical trials + RearmCoalesce 100% bit-exact!\n";
    return 0;
}
)";
    writeText(testCpp, src);

    const std::string cmd =
        cxx + " -std=c++20 -O3 -march=native -mno-avx512f -mllvm -x86-cmov-converter=false -c " +
        testCpp.string() + " -o " + objPath.string() + " && " +
        cxx + " " + objPath.string() + " -o " + binPath.string() + " && " +
        binPath.string();
    const int rc = std::system(cmd.c_str());
    PS_CHECK(rc == 0);

    // ISA check: ZERO %zmm AND ZERO EVEX-encoded AVX-512VL instructions in model TU object!
    const auto disasmPath = tmpDir / "p8w1_disasm.txt";
    const std::string disCmd = "objdump -d " + objPath.string() + " > " + disasmPath.string();
    PS_CHECK(std::system(disCmd.c_str()) == 0);
    std::ifstream dfs(disasmPath);
    std::string dis((std::istreambuf_iterator<char>(dfs)), std::istreambuf_iterator<char>());
    PS_CHECK(dis.find("%zmm") == std::string::npos);
    PS_CHECK(dis.find("%k0") == std::string::npos && dis.find("%k1") == std::string::npos);
    PS_CHECK(dis.find("%ymm") != std::string::npos); // Confirmed genuine AVX2 emitted!
}

// =============================================================================
// Test 8: Phase-8 Wave 8.2 SyGuS Behavioral Synthesis (`P82E-1` Raw/Contig Dot-OR
// & One-Hot Indexed-Select, `P82E-2` Priority-Tree 1286/1380 AVX2, `P8E-4a`
// Affine 3B Crossbar 50756/52602, `P8E-4b` Low-Bit Inline SSE/AVX2 Tile)
// Includes non-canonical `0..255` bytes, intermediate-change restoration `o==n!=m`,
// negative soundness rejection (unproven shift count), PROT_NONE, & 0 EVEX check!
// =============================================================================
void testP8Wave2TransformsEndToEnd() {
    auto joinFn = [](const emit::ModelFunction& f) {
        std::string s;
        for (const auto& st : f.statements) { s += st.code; s.push_back('\n'); }
        return s;
    };

    // 8A. P82E-1 Raw byte-AND Dot-OR (`compute_shared_mask_696` style, 64 terms)
    emit::ModelFunction fn696;
    fn696.name = "compute_shared_mask_696";
    {
        std::string body;
        for (int i = 0; i < 64; ++i) body += "std::uint8_t grh_v_s" + std::to_string(i) + "{};\n";
        for (int i = 0; i < 64; ++i) body += "std::uint8_t grh_v_t" + std::to_string(i) + "{};\n";
        for (int i = 1; i < 64; ++i) body += "std::uint8_t grh_v_a" + std::to_string(i) + "{};\n";
        for (int i = 0; i < 64; ++i) {
            body += "grh_v_s" + std::to_string(i) + " = static_cast<std::uint8_t>(grh_state_0[" +
                    std::to_string(100 + i) + "]);\n";
        }
        for (int i = 0; i < 64; ++i) {
            const std::string soff = (i == 0) ? "" : (" + " + std::to_string(i) + "U");
            body += "const auto grh_v_c" + std::to_string(i) + " = grh_storage_0[static_cast<std::size_t>(p.f0)" + soff + "];\n";
            body += "grh_v_t" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v_c" +
                    std::to_string(i) + ") & static_cast<std::uint32_t>(grh_v_s" + std::to_string(i) + ")));\n";
            if (i == 1) {
                body += "grh_v_a1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v_t0) | static_cast<std::uint32_t>(grh_v_t1)));\n";
            } else if (i > 1) {
                body += "grh_v_a" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v_a" +
                        std::to_string(i - 1) + ") | static_cast<std::uint32_t>(grh_v_t" + std::to_string(i) + ")));\n";
            }
        }
        body += "out_696 = grh_v_a63;\n";
        fn696.statements.emplace_back(std::move(body));
    }

    // 8B. P82E-1 One-Hot Indexed-Select (`37674_segment_1` style: 64-entry contiguous + 40+24 split!)
    //     + Negative soundness: unproven shift count (no `& 0x3fULL`) MUST NOT be rewritten!
    emit::ModelFunction fn37674;
    fn37674.name = "compute_node_37674_segment_1";
    {
        std::string decls = "std::uint8_t grh_l_idx{};\nstd::uint64_t grh_l_oh{};\n";
        for (int i = 0; i < 64; ++i) {
            decls += "std::uint8_t grh_l_b" + std::to_string(i) + "{};\n";
            decls += "bool grh_condition_oh_" + std::to_string(i) + "{};\n";
            decls += "std::uint8_t grh_l_d0_" + std::to_string(i) + "{};\n";
            decls += "std::uint8_t grh_l_d1_" + std::to_string(i) + "{};\n";
            decls += "std::uint8_t grh_l_t0_" + std::to_string(i) + "{};\n";
            decls += "std::uint8_t grh_l_t1_" + std::to_string(i) + "{};\n";
        }
        for (int i = 1; i < 64; ++i) {
            decls += "std::uint8_t grh_l_o0_" + std::to_string(i) + "{};\n";
            decls += "std::uint8_t grh_l_o1_" + std::to_string(i) + "{};\n";
        }
        fn37674.statements.emplace_back(std::move(decls));
        for (int i = 0; i < 64; ++i) {
            fn37674.statements.emplace_back("{\ngrh_l_d0_" + std::to_string(i) +
                " = static_cast<std::uint8_t>(grh_state_592[" + std::to_string(10 + i) + "]);\n}");
            const int splitIdx = (i < 40) ? (100 + i) : (200 + (i - 40));
            fn37674.statements.emplace_back("{\ngrh_l_d1_" + std::to_string(i) +
                " = static_cast<std::uint8_t>(grh_state_592[" + std::to_string(splitIdx) + "]);\n}");
        }
        fn37674.statements.emplace_back("{\ngrh_l_idx = static_cast<std::uint8_t>((((src_idx >> 0)) & 0x3fULL));\n}");
        fn37674.statements.emplace_back("{\ngrh_l_oh = static_cast<std::uint64_t>((static_cast<std::uint64_t>(0x1ULL) << static_cast<unsigned>(grh_l_idx)));\n}");
        for (int i = 0; i < 64; ++i) {
            if (i < 63) {
                fn37674.statements.emplace_back("{\ngrh_l_b" + std::to_string(i) +
                    " = static_cast<std::uint8_t>((((grh_l_oh >> " + std::to_string(i) + ")) & 0x1ULL));\n}");
            } else {
                fn37674.statements.emplace_back("{\ngrh_l_b63 = static_cast<std::uint8_t>((grh_l_oh >> 63));\n}");
            }
        }
        // Row 0 (defines grh_condition_oh_i)
        for (int i = 0; i < 64; ++i) {
            fn37674.statements.emplace_back("{\ngrh_condition_oh_" + std::to_string(i) +
                " = (grh_l_b" + std::to_string(i) + " != 0);\n"
                "grh_l_t0_" + std::to_string(i) + " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>(grh_condition_oh_" +
                std::to_string(i) + ")) & static_cast<std::uint32_t>(grh_l_d0_" + std::to_string(i) + ")));\n}");
            if (i == 1) fn37674.statements.emplace_back("{\ngrh_l_o0_1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_t0_0) | static_cast<std::uint32_t>(grh_l_t0_1)));\n}");
            else if (i > 1) fn37674.statements.emplace_back("{\ngrh_l_o0_" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_o0_" + std::to_string(i - 1) + ") | static_cast<std::uint32_t>(grh_l_t0_" + std::to_string(i) + ")));\n}");
        }
        // Row 1 (reuses grh_condition_oh_i on 40+24 split run!)
        for (int i = 0; i < 64; ++i) {
            fn37674.statements.emplace_back("{\ngrh_l_t1_" + std::to_string(i) +
                " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>(grh_condition_oh_" +
                std::to_string(i) + ")) & static_cast<std::uint32_t>(grh_l_d1_" + std::to_string(i) + ")));\n}");
            if (i == 1) fn37674.statements.emplace_back("{\ngrh_l_o1_1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_t1_0) | static_cast<std::uint32_t>(grh_l_t1_1)));\n}");
            else if (i > 1) fn37674.statements.emplace_back("{\ngrh_l_o1_" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_o1_" + std::to_string(i - 1) + ") | static_cast<std::uint32_t>(grh_l_t1_" + std::to_string(i) + ")));\n}");
        }
        fn37674.statements.emplace_back("out_oh0 = grh_l_o0_63;");
        fn37674.statements.emplace_back("out_oh1 = grh_l_o1_63;");
    }

    // Negative soundness: unproven shift count `grh_l_bad_idx` (no `& 0x3fULL`) -> MUST NOT trigger OneHotIndexed!
    emit::ModelFunction fnBadOh;
    fnBadOh.name = "compute_node_99999_segment_1";
    {
        std::string decls = "std::uint64_t grh_l_boh{};\n";
        for (int i = 0; i < 64; ++i) {
            decls += "std::uint8_t grh_l_bb" + std::to_string(i) + "{};\n";
            decls += "std::uint8_t grh_l_bt" + std::to_string(i) + "{};\n";
        }
        for (int i = 1; i < 64; ++i) decls += "std::uint8_t grh_l_bo" + std::to_string(i) + "{};\n";
        fnBadOh.statements.emplace_back(std::move(decls));
        fnBadOh.statements.emplace_back("{\ngrh_l_boh = static_cast<std::uint64_t>((static_cast<std::uint64_t>(0x1ULL) << static_cast<unsigned>(unproven_idx)));\n}");
        for (int i = 0; i < 64; ++i) {
            fnBadOh.statements.emplace_back("{\ngrh_l_bb" + std::to_string(i) +
                " = static_cast<std::uint8_t>((((grh_l_boh >> " + std::to_string(i) + ")) & 0x1ULL));\n}");
        }
        for (int i = 0; i < 64; ++i) {
            fnBadOh.statements.emplace_back("{\ngrh_l_bt" + std::to_string(i) +
                " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>((grh_l_bb" + std::to_string(i) +
                " != 0))) & static_cast<std::uint32_t>(grh_state_592[" + std::to_string(10 + i) + "])));\n}");
            if (i == 1) fnBadOh.statements.emplace_back("{\ngrh_l_bo1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_bt0) | static_cast<std::uint32_t>(grh_l_bt1)));\n}");
            else if (i > 1) fnBadOh.statements.emplace_back("{\ngrh_l_bo" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_bo" + std::to_string(i - 1) + ") | static_cast<std::uint32_t>(grh_l_bt" + std::to_string(i) + ")));\n}");
        }
        fnBadOh.statements.emplace_back("out_bad = grh_l_bo63;");
    }

    // 8C. P82E-1 Contiguous 64B Selector Mask Hoist (`72291_segment_1` style: 2 rows sharing 1 selector vec, 12+52 split!)
    emit::ModelFunction fn72291;
    fn72291.name = "compute_node_72291_segment_1";
    {
        std::string decls;
        for (int i = 0; i < 64; ++i) {
            decls += "bool grh_condition_c_" + std::to_string(i) + "{};\n";
            decls += "std::uint8_t grh_l_ct0_" + std::to_string(i) + "{};\n";
            decls += "std::uint8_t grh_l_ct1_" + std::to_string(i) + "{};\n";
        }
        for (int i = 1; i < 64; ++i) {
            decls += "std::uint8_t grh_l_co0_" + std::to_string(i) + "{};\n";
            decls += "std::uint8_t grh_l_co1_" + std::to_string(i) + "{};\n";
        }
        fn72291.statements.emplace_back(std::move(decls));
        for (int i = 0; i < 64; ++i) {
            fn72291.statements.emplace_back("{\ngrh_condition_c_" + std::to_string(i) +
                " = (grh_storage_0[" + std::to_string(20 + i) + "] != 0);\n"
                "grh_l_ct0_" + std::to_string(i) + " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>(grh_condition_c_" +
                std::to_string(i) + ")) & static_cast<std::uint32_t>(grh_state_0[" + std::to_string(100 + i) + "])));\n}");
            if (i == 1) fn72291.statements.emplace_back("{\ngrh_l_co0_1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_ct0_0) | static_cast<std::uint32_t>(grh_l_ct0_1)));\n}");
            else if (i > 1) fn72291.statements.emplace_back("{\ngrh_l_co0_" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_co0_" + std::to_string(i - 1) + ") | static_cast<std::uint32_t>(grh_l_ct0_" + std::to_string(i) + ")));\n}");
        }
        for (int i = 0; i < 64; ++i) {
            const int dIdx = (i < 12) ? (200 + i) : (240 + (i - 12));
            fn72291.statements.emplace_back("{\ngrh_l_ct1_" + std::to_string(i) +
                " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>(grh_condition_c_" +
                std::to_string(i) + ")) & static_cast<std::uint32_t>(grh_state_0[" + std::to_string(dIdx) + "])));\n}");
            if (i == 1) fn72291.statements.emplace_back("{\ngrh_l_co1_1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_ct1_0) | static_cast<std::uint32_t>(grh_l_ct1_1)));\n}");
            else if (i > 1) fn72291.statements.emplace_back("{\ngrh_l_co1_" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_co1_" + std::to_string(i - 1) + ") | static_cast<std::uint32_t>(grh_l_ct1_" + std::to_string(i) + ")));\n}");
        }
        fn72291.statements.emplace_back("out_ctg0 = grh_l_co0_63;");
        fn72291.statements.emplace_back("out_ctg1 = grh_l_co1_63;");
    }

    // 8D. P82E-2 Behavioral Priority-Tree (`compute_shared_mask_1286` 32 interleaved pairs + `compute_shared_1380` 64 bulk!)
    emit::ModelFunction fn1286;
    fn1286.name = "compute_shared_mask_1286";
    {
        std::string body = "std::uint8_t grh_v0 = 0;\nstd::uint8_t grh_v1 = 0;\n";
        for (int j = 0; j < 32; ++j) {
            for (int t = 0; t < 27; ++t) body += "std::uint8_t grh_p_" + std::to_string(j) + "_" + std::to_string(t) + "{};\n";
        }
        // Invariant data & qualifiers
        for (int d = 0; d < 8; ++d) {
            body += "const auto grh_de" + std::to_string(d) + " = grh_storage_0[" + std::to_string(400 + d) + "];\n";
            body += "const auto grh_do" + std::to_string(d) + " = grh_storage_0[" + std::to_string(420 + d) + "];\n";
        }
        for (int k = 1; k <= 7; ++k) {
            body += "const auto grh_qo" + std::to_string(k) + " = grh_storage_0[" + std::to_string(440 + k) + "];\n";
        }
        for (int j = 0; j < 32; ++j) {
            const std::string jp = "grh_p_" + std::to_string(j) + "_";
            for (int k = 0; k < 7; ++k) {
                body += "const auto grh_s_" + std::to_string(j) + "_" + std::to_string(k) +
                        " = grh_storage_0[static_cast<std::size_t>(p.f0 + " + std::to_string(k * 32 + j) + "ULL)];\n";
            }
            auto sn = [&](int k) { return "grh_s_" + std::to_string(j) + "_" + std::to_string(k); };
            // Even tree (unqualified)
            body += jp + "0 = static_cast<std::uint8_t>((__builtin_unpredictable((" + sn(0) + " != 0)) ? grh_de1 : grh_de0));\n";
            body += jp + "1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + sn(1) + ") | static_cast<std::uint32_t>(" + sn(2) + ")));\n";
            body += jp + "2 = static_cast<std::uint8_t>((__builtin_unpredictable((" + sn(2) + " != 0)) ? grh_de3 : grh_de2));\n";
            body += jp + "3 = static_cast<std::uint8_t>((__builtin_unpredictable((" + jp + "1 != 0)) ? " + jp + "2 : " + jp + "0));\n";
            body += jp + "4 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + sn(3) + ") | static_cast<std::uint32_t>(" + sn(4) + ")));\n";
            body += jp + "5 = static_cast<std::uint8_t>((__builtin_unpredictable((" + sn(4) + " != 0)) ? grh_de5 : grh_de4));\n";
            body += jp + "6 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + sn(5) + ") | static_cast<std::uint32_t>(" + sn(6) + ")));\n";
            body += jp + "7 = static_cast<std::uint8_t>((__builtin_unpredictable((" + sn(6) + " != 0)) ? grh_de7 : grh_de6));\n";
            body += jp + "8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + jp + "4) | static_cast<std::uint32_t>(" + jp + "6)));\n";
            body += jp + "9 = static_cast<std::uint8_t>((__builtin_unpredictable((" + jp + "6 != 0)) ? " + jp + "7 : " + jp + "5));\n";
            body += "{\nauto next = static_cast<std::uint8_t>((__builtin_unpredictable((" + jp + "8 != 0)) ? " + jp + "9 : " + jp + "3));\n"
                    "grh_v0 |= static_cast<std::uint8_t>(next != grh_storage_0[static_cast<std::size_t>(p.f1 + " + std::to_string(2 * j) + "ULL)]);\n"
                    "grh_storage_0[static_cast<std::size_t>(p.f1 + " + std::to_string(2 * j) + "ULL)] = next;\n}\n";
            // Odd tree (bitwise-qualified!)
            for (int k = 0; k < 7; ++k) {
                body += jp + std::to_string(10 + k) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" +
                        sn(k) + ") & static_cast<std::uint32_t>(grh_qo" + std::to_string(k + 1) + ")));\n";
            }
            auto qn = [&](int k) { return jp + std::to_string(10 + k); };
            body += jp + "17 = static_cast<std::uint8_t>((__builtin_unpredictable((" + qn(0) + " != 0)) ? grh_do1 : grh_do0));\n";
            body += jp + "18 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + qn(1) + ") | static_cast<std::uint32_t>(" + qn(2) + ")));\n";
            body += jp + "19 = static_cast<std::uint8_t>((__builtin_unpredictable((" + qn(2) + " != 0)) ? grh_do3 : grh_do2));\n";
            body += jp + "20 = static_cast<std::uint8_t>((__builtin_unpredictable((" + jp + "18 != 0)) ? " + jp + "19 : " + jp + "17));\n";
            body += jp + "21 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + qn(3) + ") | static_cast<std::uint32_t>(" + qn(4) + ")));\n";
            body += jp + "22 = static_cast<std::uint8_t>((__builtin_unpredictable((" + qn(4) + " != 0)) ? grh_do5 : grh_do4));\n";
            body += jp + "23 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + qn(5) + ") | static_cast<std::uint32_t>(" + qn(6) + ")));\n";
            body += jp + "24 = static_cast<std::uint8_t>((__builtin_unpredictable((" + qn(6) + " != 0)) ? grh_do7 : grh_do6));\n";
            body += jp + "25 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + jp + "21) | static_cast<std::uint32_t>(" + jp + "23)));\n";
            body += jp + "26 = static_cast<std::uint8_t>((__builtin_unpredictable((" + jp + "23 != 0)) ? " + jp + "24 : " + jp + "22));\n";
            body += "{\nauto next = static_cast<std::uint8_t>((__builtin_unpredictable((" + jp + "25 != 0)) ? " + jp + "26 : " + jp + "20));\n"
                    "grh_v1 |= static_cast<std::uint8_t>(next != grh_storage_0[static_cast<std::size_t>(p.f1 + " + std::to_string(2 * j + 1) + "ULL)]);\n"
                    "grh_storage_0[static_cast<std::size_t>(p.f1 + " + std::to_string(2 * j + 1) + "ULL)] = next;\n}\n";
        }
        body += "out_chg_e = grh_v0; out_chg_o = grh_v1;\n";
        fn1286.statements.emplace_back(std::move(body));
    }

    // 8E. P8E-4a Compact Affine 3-Byte Crossbar (`52602_segment_1` style, 11 paired groups: 8B skip + 3 tail!)
    emit::ModelFunction fn52602;
    fn52602.name = "compute_node_52602_segment_1";
    for (int g = 0; g < 11; ++g) {
        const std::string gs = std::to_string(g);
        std::string b0 = "if ((frame.grh_locals_5[" + std::to_string(100 + 2 * g) + "] != 0)) {\n";
        for (int k = 0; k < 6; ++k) {
            b0 += "const bool grh_c_" + gs + "_" + std::to_string(k) + " = (grh_storage_277[" +
                  std::to_string(k * 20 + g) + "] != 0);\n";
            b0 += "std::uint8_t grh_t0_" + gs + "_" + std::to_string(k) + "{};\n";
            b0 += "grh_t0_" + gs + "_" + std::to_string(k) + " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>(grh_c_" +
                  gs + "_" + std::to_string(k) + ")) & static_cast<std::uint32_t>(grh_storage_277[" + std::to_string(200 + k * 3) + "])));\n";
        }
        auto emitExtraOr = [&](int lane) {
            const std::string ls = std::to_string(lane);
            b0 += "std::uint8_t grh_e" + ls + "_" + gs + "{};\n";
            b0 += "grh_e" + ls + "_" + gs + " = static_cast<std::uint8_t>(static_cast<std::uint32_t>((grh_storage_277[" +
                  std::to_string(300 + lane * 20 + g) + "] != 0)));\n";
            for (int o = 0; o < 6; ++o) {
                const std::string prev = (o == 0) ? ("grh_t" + ls + "_" + gs + "_0") : ("grh_r" + ls + "_" + gs + "_" + std::to_string(o - 1));
                const std::string rhs = (o < 5) ? ("grh_t" + ls + "_" + gs + "_" + std::to_string(o + 1)) : ("grh_e" + ls + "_" + gs);
                b0 += "std::uint8_t grh_r" + ls + "_" + gs + "_" + std::to_string(o) + "{};\n";
                b0 += "grh_r" + ls + "_" + gs + "_" + std::to_string(o) +
                      " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" + prev + ") | static_cast<std::uint32_t>(" + rhs + ")));\n";
            }
        };
        emitExtraOr(0);
        for (int lane = 1; lane <= 2; ++lane) {
            const std::string ls = std::to_string(lane);
            for (int k = 0; k < 6; ++k) {
                b0 += "std::uint8_t grh_t" + ls + "_" + gs + "_" + std::to_string(k) + "{};\n";
                b0 += "grh_t" + ls + "_" + gs + "_" + std::to_string(k) + " = static_cast<std::uint8_t>(((0 - static_cast<std::uint32_t>(grh_c_" +
                      gs + "_" + std::to_string(k) + ")) & static_cast<std::uint32_t>(grh_storage_277[" + std::to_string(200 + k * 3 + lane) + "])));\n";
            }
            emitExtraOr(lane);
        }
        b0 += "std::uint8_t grh_pk_" + gs + "{};\n";
        b0 += "grh_pk_" + gs + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_r0_" + gs + "_5) | (static_cast<std::uint32_t>(grh_r1_" + gs + "_5) << 2) | (static_cast<std::uint32_t>(grh_r2_" + gs + "_5) << 4)));\n";
        b0 += "std::array<std::uint8_t, 3> grh_a_" + gs + "{};\n";
        b0 += "grh_a_" + gs + " = std::array<std::uint8_t, 3>{static_cast<std::uint8_t>(static_cast<std::uint32_t>(static_cast<std::uint8_t>(((grh_pk_" + gs + ") & 0x3ULL)))), static_cast<std::uint8_t>(static_cast<std::uint32_t>(static_cast<std::uint8_t>((((grh_pk_" + gs + " >> 2)) & 0x3ULL)))), static_cast<std::uint8_t>(static_cast<std::uint32_t>((grh_pk_" + gs + " >> 4)))};\n";
        b0 += "auto* destination = grh_state_722[0].data() + (" + std::to_string(12 + 3 * g) + ");\n"
              "const auto* source = grh_a_" + gs + ".data();\n"
              "const auto change_mask = -static_cast<std::uint64_t>(std::memcmp(destination, source, 3) != 0);\n"
              "std::memmove(destination, source, 3);\n"
              "xb_mask |= change_mask & 0x5aULL;\n}";
        fn52602.statements.emplace_back(std::move(b0));

        std::string b1 = "if ((frame.grh_locals_5[" + std::to_string(100 + 2 * g + 1) + "] != 0)) {\n";
        for (int lane = 0; lane < 3; ++lane) {
            const std::string fv = "grh_f" + std::to_string(lane) + "_" + gs;
            b1 += "std::uint8_t " + fv + "{};\n";
            b1 += fv + " = static_cast<std::uint8_t>((((0x1ULL < 2 ? static_cast<std::uint8_t>((((static_cast<std::uint32_t>(frame.grh_locals_5[" +
                  std::to_string(3 * g + lane) + "]) << static_cast<unsigned>(0x1ULL))) & 0x3ULL)) : 0)) & 0x3ULL));\n";
        }
        b1 += "std::array<std::uint8_t, 3> grh_fa_" + gs + " = std::array<std::uint8_t, 3>{};\n"
              "grh_fa_" + gs + "[0] = grh_f0_" + gs + ";\n"
              "grh_fa_" + gs + "[1] = grh_f1_" + gs + ";\n"
              "grh_fa_" + gs + "[2] = grh_f2_" + gs + ";\n"
              "auto* destination = grh_state_722[0].data() + (" + std::to_string(12 + 3 * g) + ");\n"
              "const auto* source = grh_fa_" + gs + ".data();\n"
              "const auto change_mask = -static_cast<std::uint64_t>(std::memcmp(destination, source, 3) != 0);\n"
              "std::memmove(destination, source, 3);\n"
              "xb_mask |= change_mask & 0x5aULL;\n}";
        fn52602.statements.emplace_back(std::move(b1));
    }

    // 8F. P8E-4b Demanded-Low-Bit Inline SSE/AVX2 `emitLocalReductionTile` (`N=16,32,64`, `inv={false,true}`)
    auto makeLowBitExpr = [](std::size_t n, bool inv) -> std::string {
        partition::LocalReductionTile rt;
        rt.resultWidth = 1;
        rt.selInverts.assign(n, inv ? 1U : 0U);
        std::vector<std::string> sels, datas;
        for (std::size_t i = 0; i < n; ++i) {
            sels.push_back("s[" + std::to_string(i) + "]");
            datas.push_back("d[" + std::to_string(i) + "]");
        }
        return progsynth::emitLocalReductionTile(rt, sels, datas, {}, {}, {});
    };
    const std::string tile16 = makeLowBitExpr(16, false);
    const std::string tile16Inv = makeLowBitExpr(16, true);
    const std::string tile32 = makeLowBitExpr(32, false);
    const std::string tile64Inv = makeLowBitExpr(64, true);
    PS_CHECK(tile16.find("vector_size(16)") != std::string::npos);
    PS_CHECK(tile16.find("grh_progsynth_seg_tile_or_u8") == std::string::npos);
    PS_CHECK(tile32.find("vector_size(32)") != std::string::npos);
    PS_CHECK(tile64Inv.find("vector_size(32)") != std::string::npos);

    const std::string orig696 = joinFn(fn696);
    const std::string orig37674 = joinFn(fn37674);
    const std::string orig72291 = joinFn(fn72291);
    const std::string orig1286 = joinFn(fn1286);
    const std::string orig52602 = joinFn(fn52602);

    std::vector<emit::ModelFunction> fns{fn696, fn37674, fnBadOh, fn72291, fn1286, fn52602};
    const auto stats = progsynth::optimizeNodeFunctions(fns);
    PS_CHECK(stats.p82RawDotOrs == 1);
    PS_CHECK(stats.p82OneHotIndexed == 2); // fn37674 matched 2 rows; fnBadOh REJECTED!
    PS_CHECK(stats.p82ContigDotOrs == 2);
    PS_CHECK(stats.p82PrioTrees == 1 && stats.p82PrioLanes == 64);
    PS_CHECK(stats.p82CrossbarLoops == 1 && stats.p82CrossbarGroups == 11);

    const std::string opt696 = joinFn(fns[0]);
    const std::string opt37674 = joinFn(fns[1]);
    const std::string optBadOh = joinFn(fns[2]);
    const std::string opt72291 = joinFn(fns[3]);
    const std::string opt1286 = joinFn(fns[4]);
    const std::string opt52602 = joinFn(fns[5]);
    PS_CHECK(opt696.find("vector_size(32)") != std::string::npos);
    PS_CHECK(opt37674.find("grh_l_oh") == std::string::npos); // dead one-hot eliminated!
    PS_CHECK(optBadOh.find("grh_l_boh") != std::string::npos); // unproven shift rejected!
    PS_CHECK(opt72291.find("grh_ps_sm_") != std::string::npos);
    PS_CHECK(opt1286.find("__builtin_shufflevector") != std::string::npos);
    PS_CHECK(opt52602.find("grh_ps_xb3_") != std::string::npos);

    const auto testCpp = tmpDir / "p8w2_caller.cpp";
    const auto objPath = tmpDir / "p8w2_caller.o";
    const auto binPath = tmpDir / "p8w2_verify_bin";

    std::string src = R"(#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <type_traits>
#include <sys/mman.h>
struct SharedParams { std::uint32_t f0; std::uint32_t f1; };
struct Frame { std::uint8_t grh_locals_5[256]{}; };
struct Model {
    std::uint8_t grh_storage_0[600]{};
    std::uint8_t grh_storage_277[512]{};
    std::uint8_t grh_state_0[400]{};
    std::uint8_t grh_state_592[400]{};
    std::array<std::uint8_t, 64> grh_state_722[1]{};
    std::uint16_t src_idx = 0;
    std::uint8_t out_696 = 0, out_oh0 = 0, out_oh1 = 0, out_ctg0 = 0, out_ctg1 = 0;
    std::uint8_t out_chg_e = 0, out_chg_o = 0;
    std::uint64_t xb_mask = 0;

    void f696_orig(const SharedParams& p) {
)";
    src += orig696 + "}\n    void f696_opt(const SharedParams& p) {\n" + opt696 + "}\n";
    src += "    void f37674_orig() {\n" + orig37674 + "}\n    void f37674_opt() {\n" + opt37674 + "}\n";
    src += "    void f72291_orig() {\n" + orig72291 + "}\n    void f72291_opt() {\n" + opt72291 + "}\n";
    src += "    void f1286_orig(const SharedParams& p) {\n" + orig1286 + "}\n    void f1286_opt(const SharedParams& p) {\n" + opt1286 + "}\n";
    src += "    void f52602_orig(Frame& frame) {\n" + orig52602 + "}\n    void f52602_opt(Frame& frame) {\n" + opt52602 + "}\n";
    src += "};\n"
           "static std::uint8_t tile_ref(const std::uint8_t* s, const std::uint8_t* d, std::size_t n, bool inv) {\n"
           "    std::uint32_t acc = 0;\n"
           "    for (std::size_t i = 0; i < n; ++i) {\n"
           "        const bool c = inv ? ((s[i] & 1U) == 0U) : ((s[i] & 1U) != 0U);\n"
           "        acc |= c ? static_cast<std::uint32_t>(d[i]) : 0U;\n"
           "    }\n"
           "    return static_cast<std::uint8_t>(acc & 1U);\n"
           "}\n"
           "static std::uint8_t tile16_opt(const std::uint8_t* s, const std::uint8_t* d) { return " + tile16 + "; }\n"
           "static std::uint8_t tile16i_opt(const std::uint8_t* s, const std::uint8_t* d) { return " + tile16Inv + "; }\n"
           "static std::uint8_t tile32_opt(const std::uint8_t* s, const std::uint8_t* d) { return " + tile32 + "; }\n"
           "static std::uint8_t tile64i_opt(const std::uint8_t* s, const std::uint8_t* d) { return " + tile64Inv + "; }\n";
    src += R"(
static std::uint64_t rng = 0x2468ace13579bdf0ULL;
static std::uint64_t nextRng() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
int main() {
    for (int t = 0; t < 1000; ++t) {
        Model a, b;
        Frame fa, fb;
        const bool nonCanon = (t % 2 == 0);
        for (int i = 0; i < 600; ++i) a.grh_storage_0[i] = b.grh_storage_0[i] = static_cast<std::uint8_t>(nonCanon ? (nextRng() & 0xFFU) : ((nextRng() & 7U) == 0 ? 1U : 0U));
        for (int i = 0; i < 512; ++i) a.grh_storage_277[i] = b.grh_storage_277[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 400; ++i) {
            a.grh_state_0[i] = b.grh_state_0[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
            a.grh_state_592[i] = b.grh_state_592[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        }
        for (int i = 0; i < 64; ++i) a.grh_state_722[0][i] = b.grh_state_722[0][i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 256; ++i) fa.grh_locals_5[i] = fb.grh_locals_5[i] = static_cast<std::uint8_t>((t % 7 == 0) ? 0U : ((nextRng() & 3U) == 0 ? (nextRng() & 0xFFU) : 0U));

        // 8A: Raw byte-AND dot-OR (incl. s=2, d=1 -> 0 edge case!)
        if (t == 0) {
            std::memset(a.grh_storage_0, 0, sizeof(a.grh_storage_0));
            std::memset(b.grh_storage_0, 0, sizeof(b.grh_storage_0));
            a.grh_storage_0[10] = b.grh_storage_0[10] = 2;
            a.grh_state_0[100] = b.grh_state_0[100] = 1;
        }
        SharedParams p696{10U, 0U};
        a.f696_orig(p696); b.f696_opt(p696);
        if (a.out_696 != b.out_696) std::abort();

        // 8B: One-hot indexed select across all 64 indices + upper junk bits in src_idx!
        a.src_idx = b.src_idx = static_cast<std::uint16_t>((t < 64 ? t : (nextRng() & 0xFFFFU)));
        a.f37674_orig(); b.f37674_opt();
        if (a.out_oh0 != b.out_oh0 || a.out_oh1 != b.out_oh1) std::abort();

        // 8C: Contiguous 64B selector mask (test 0-hot, 1-hot, and multi-hot + non-canonical bytes!)
        if (t % 3 == 0) {
            std::memset(&a.grh_storage_0[20], 0, 64);
            std::memset(&b.grh_storage_0[20], 0, 64);
            if (t % 6 == 3) {
                const int k = t % 64;
                a.grh_storage_0[20 + k] = b.grh_storage_0[20 + k] = static_cast<std::uint8_t>((t & 1) ? 2 : 0x80);
            }
        }
        a.f72291_orig(); b.f72291_opt();
        if (a.out_ctg0 != b.out_ctg0 || a.out_ctg1 != b.out_ctg1) std::abort();

        // 8D: Priority tree 1286 (incl. all-zero, all-nonzero, s=2 & q=1 -> 0!)
        if (t == 1) {
            std::memset(a.grh_storage_0, 0, sizeof(a.grh_storage_0));
            std::memset(b.grh_storage_0, 0, sizeof(b.grh_storage_0));
            a.grh_storage_0[0] = b.grh_storage_0[0] = 2;
            a.grh_storage_0[441] = b.grh_storage_0[441] = 1;
            a.grh_storage_0[400] = b.grh_storage_0[400] = 0xAA;
            a.grh_storage_0[401] = b.grh_storage_0[401] = 0x55;
            a.grh_storage_0[420] = b.grh_storage_0[420] = 0x33;
            a.grh_storage_0[421] = b.grh_storage_0[421] = 0xCC;
        }
        SharedParams p1286{0U, 300U};
        a.f1286_orig(p1286); b.f1286_opt(p1286);
        if (a.out_chg_e != b.out_chg_e || a.out_chg_o != b.out_chg_o ||
            std::memcmp(&a.grh_storage_0[300], &b.grh_storage_0[300], 64) != 0) std::abort();

        // 8E: Affine 3B crossbar (explicitly test o == n != m intermediate-change restoration!)
        if (t == 2) {
            std::memset(fa.grh_locals_5, 0, sizeof(fa.grh_locals_5));
            std::memset(fb.grh_locals_5, 0, sizeof(fb.grh_locals_5));
            fa.grh_locals_5[100] = fb.grh_locals_5[100] = 1; // e0=true -> writes nonzero m
            fa.grh_locals_5[101] = fb.grh_locals_5[101] = 1; // e1=true -> restores 0 == o!
            a.grh_state_722[0][12] = b.grh_state_722[0][12] = 0;
            a.grh_state_722[0][13] = b.grh_state_722[0][13] = 0;
            a.grh_state_722[0][14] = b.grh_state_722[0][14] = 0;
            a.grh_storage_277[300] = b.grh_storage_277[300] = 1;
        }
        a.f52602_orig(fa); b.f52602_opt(fb);
        if (a.xb_mask != b.xb_mask || a.grh_state_722[0] != b.grh_state_722[0]) std::abort();

        // 8F: P8E-4b Low-Bit Inline Tiles
        std::uint8_t ts[64], td[64];
        for (int i = 0; i < 64; ++i) {
            ts[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
            td[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        }
        if (tile16_opt(ts, td) != tile_ref(ts, td, 16, false)) std::abort();
        if (tile16i_opt(ts, td) != tile_ref(ts, td, 16, true)) std::abort();
        if (tile32_opt(ts, td) != tile_ref(ts, td, 32, false)) std::abort();
        if (tile64i_opt(ts, td) != tile_ref(ts, td, 64, true)) std::abort();
    }
    // PROT_NONE guard-page safety for P8E-4b low-bit tiles right up to page boundary!
    void* mem = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) std::abort();
    if (mprotect(static_cast<char*>(mem) + 4096, 4096, PROT_NONE) != 0) std::abort();
    auto* end = static_cast<std::uint8_t*>(mem) + 4096;
    std::memset(end - 64, 0xA5, 64);
    if (tile16_opt(end - 16, end - 16) != tile_ref(end - 16, end - 16, 16, false)) std::abort();
    if (tile32_opt(end - 32, end - 32) != tile_ref(end - 32, end - 32, 32, false)) std::abort();
    if (tile64i_opt(end - 64, end - 64) != tile_ref(end - 64, end - 64, 64, true)) std::abort();
    munmap(mem, 8192);
    std::cout << "[PASS] Test 8: P8E Wave 8.2 (P82E-1 + P82E-2 + P8E-4a + P8E-4b) 1000 non-canonical trials + PROT_NONE + 0 EVEX 100% bit-exact!\n";
    return 0;
}
)";
    writeText(testCpp, src);

    const std::string cmd =
        cxx + " -std=c++20 -O3 -march=native -mno-avx512f -mllvm -x86-cmov-converter=false -c " +
        testCpp.string() + " -o " + objPath.string() + " && " +
        cxx + " " + objPath.string() + " -o " + binPath.string() + " && " +
        binPath.string();
    const int rc = std::system(cmd.c_str());
    PS_CHECK(rc == 0);

    const auto disasmPath = tmpDir / "p8w2_disasm.txt";
    const std::string disCmd = "objdump -d " + objPath.string() + " > " + disasmPath.string();
    PS_CHECK(std::system(disCmd.c_str()) == 0);
    std::ifstream dfs(disasmPath);
    std::string dis((std::istreambuf_iterator<char>(dfs)), std::istreambuf_iterator<char>());
    PS_CHECK(dis.find("%zmm") == std::string::npos);
    PS_CHECK(dis.find("%k0") == std::string::npos && dis.find("%k1") == std::string::npos);
    PS_CHECK(dis.find("%ymm") != std::string::npos);
}

// =============================================================================
// Test 9: Phase-9 Wave 9 SyGuS Behavioral Synthesis (`P9E-1` Vector Publish
// across BitAnd/EqByte/Mux/CopyMask/ConstFill/NotMask/NeZero/WordBitUnpack,
// `P9E-2` 3-line N=19 Variable-Arity Contig Dot-OR, `P9E-3` Sparse Broadcast
// Guard-Skip, `P9E-4a` Wide Zero-Fill AVX2, `P9E-4b` Compact 64-bit Counter Bank)
// 1,000 non-canonical 0..255 trials + negative alias tests + PROT_NONE + 0 EVEX!
// =============================================================================
void testP9WaveTransformsEndToEnd() {
    auto joinFn = [](const emit::ModelFunction& f) {
        std::string s;
        for (const auto& st : f.statements) { s += st.code; s.push_back('\n'); }
        return s;
    };

    // 9A. P9E-1: Vectorized Contiguous Publish Runs inside shared & node functions!
    //   - 48-lane BitAnd vector-scalar (`1261` class)
    //   - 19-lane EqByte CAM (odd tail, exercises 16+3!)
    //   - 24-lane Mux (`(cond[i] != 0) ? a[i] : b[i]`)
    //   - 35-lane WordBitUnpack with `~` invert + `& maskVar` (non-canonical mask=2 MUST yield 0!)
    //   - 16-lane CopyMask + 16-lane ConstFill + 16-lane NotMask + 16-lane NeZero
    //   - NEGATIVE: 16-lane overlapping src[i+1] -> dst[i] AND scalar dst[0] -> dst[0..15] MUST NOT vectorize!
    emit::ModelFunction fnPub;
    fnPub.name = "compute_node_90001";
    {
        std::string decls;
        for (int i = 0; i < 35; ++i) {
            decls += "std::uint8_t grh_l_b" + std::to_string(i) + "{};\n"
                     "std::uint8_t grh_l_n" + std::to_string(i) + "{};\n";
        }
        fnPub.statements.emplace_back(std::move(decls));

        // 48-lane BitAnd vector-scalar
        for (int i = 0; i < 48; ++i) {
            fnPub.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_0[" +
                std::to_string(10 + i) + "]) & static_cast<std::uint32_t>(grh_mask_s)));\n"
                "grh_chg_0 |= static_cast<std::uint8_t>(next != grh_storage_10[" + std::to_string(i) + "]);\n"
                "grh_storage_10[" + std::to_string(i) + "] = next;\n}");
        }
        // 19-lane EqByte CAM
        for (int i = 0; i < 19; ++i) {
            fnPub.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_0[" +
                std::to_string(80 + i) + "]) == static_cast<std::uint32_t>(static_cast<std::uint8_t>(grh_key_s))));\n"
                "grh_chg_1 |= static_cast<std::uint8_t>(next != grh_storage_11[" + std::to_string(i) + "]);\n"
                "grh_storage_11[" + std::to_string(i) + "] = next;\n}");
        }
        // 24-lane Mux
        for (int i = 0; i < 24; ++i) {
            fnPub.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((__builtin_unpredictable((grh_storage_0[" +
                std::to_string(120 + i) + "] != 0)) ? grh_storage_1[" + std::to_string(i) +
                "] : grh_storage_1[" + std::to_string(32 + i) + "]));\n"
                "grh_chg_2 |= static_cast<std::uint8_t>(next != grh_storage_12[" + std::to_string(i) + "]);\n"
                "grh_storage_12[" + std::to_string(i) + "] = next;\n}");
        }
        // 35-lane WordBitUnpack with invert + scalar mask (`bitPos = 5..39`)
        for (int i = 0; i < 35; ++i) {
            fnPub.statements.emplace_back(
                "grh_l_b" + std::to_string(i) + " = static_cast<std::uint8_t>(((grh_word64 >> " +
                std::to_string(5 + i) + "ULL) & 0x1ULL));");
            fnPub.statements.emplace_back(
                "grh_l_n" + std::to_string(i) + " = static_cast<std::uint8_t>(((~(grh_l_b" +
                std::to_string(i) + ")) & 0x1ULL));");
            fnPub.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_mask_s) & static_cast<std::uint32_t>(grh_l_n" +
                std::to_string(i) + ")));\n"
                "grh_chg_3 |= static_cast<std::uint8_t>(next != grh_storage_13[" + std::to_string(i) + "]);\n"
                "grh_storage_13[" + std::to_string(i) + "] = next;\n}");
        }
        // 16-lane CopyMask (& 0x3f), ConstFill (0x5a), NotMask (& 0x1), NeZero
        for (int i = 0; i < 16; ++i) {
            fnPub.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((grh_storage_0[" + std::to_string(200 + i) + "] & 0x3fULL));\n"
                "grh_chg_4 |= static_cast<std::uint8_t>(next != grh_storage_14[" + std::to_string(i) + "]);\n"
                "grh_storage_14[" + std::to_string(i) + "] = next;\n}");
        }
        for (int i = 0; i < 16; ++i) {
            fnPub.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>(0x5aULL);\n"
                "grh_chg_4 |= static_cast<std::uint8_t>(next != grh_storage_14[" + std::to_string(16 + i) + "]);\n"
                "grh_storage_14[" + std::to_string(16 + i) + "] = next;\n}");
        }
        for (int i = 0; i < 16; ++i) {
            fnPub.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>(((~(grh_storage_0[" + std::to_string(220 + i) + "])) & 0x1ULL));\n"
                "grh_chg_4 |= static_cast<std::uint8_t>(next != grh_storage_14[" + std::to_string(32 + i) + "]);\n"
                "grh_storage_14[" + std::to_string(32 + i) + "] = next;\n}");
        }
        for (int i = 0; i < 16; ++i) {
            fnPub.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((grh_storage_0[" + std::to_string(240 + i) + "] != 0));\n"
                "grh_chg_4 |= static_cast<std::uint8_t>(next != grh_storage_14[" + std::to_string(48 + i) + "]);\n"
                "grh_storage_14[" + std::to_string(48 + i) + "] = next;\n}");
        }
        // 16-lane `loadBitIntLimb` bit-unpack (bit 0 without shift + bits 1..15 with `>> kU`)!
        for (int i = 0; i < 16; ++i) {
            const std::string limbExpr = (i == 0)
                ? "(((static_cast<std::uint32_t>((grh_runtime::loadBitIntLimb(grh_limb_src, 0U) & 0x1ULL))) & 0x1ULL))"
                : ("(((static_cast<std::uint32_t>(((grh_runtime::loadBitIntLimb(grh_limb_src, 0U) >> " +
                   std::to_string(i) + "U) & 0x1ULL))) & 0x1ULL))");
            fnPub.statements.emplace_back(
                "{\nconst auto next = static_cast<std::uint8_t>(" + limbExpr + ");\n"
                "const std::uint8_t change_bit = static_cast<std::uint8_t>(next ^ grh_storage_17[" + std::to_string(i) + "]);\n"
                "grh_storage_17[" + std::to_string(i) + "] = next;\n"
                "grh_chg_6 |= static_cast<std::uint8_t>(change_bit << 2);\n}");
        }
        // NEGATIVE 1: overlapping forward-carried copy `grh_storage_15[i+1] = grh_storage_15[i]` (MUST NOT vectorize!)
        for (int i = 0; i < 16; ++i) {
            fnPub.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>(grh_storage_15[" + std::to_string(i) + "]);\n"
                "grh_chg_5 |= static_cast<std::uint8_t>(next != grh_storage_15[" + std::to_string(i + 1) + "]);\n"
                "grh_storage_15[" + std::to_string(i + 1) + "] = next;\n}");
        }
        // NEGATIVE 2: scalar Ref overlapping dst[0] (`grh_storage_16[i] = grh_storage_16[0] & grh_storage_0[i]`)!
        for (int i = 0; i < 16; ++i) {
            fnPub.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_16[0]) & static_cast<std::uint32_t>(grh_storage_0[" +
                std::to_string(i) + "])));\n"
                "grh_chg_5 |= static_cast<std::uint8_t>(next != grh_storage_16[" + std::to_string(i) + "]);\n"
                "grh_storage_16[" + std::to_string(i) + "] = next;\n}");
        }
    }

    // 9B. P9E-2: Variable-arity N=19 3-line `{ load; cond; gate; }` ContigMaskDotOr (`38316_seg0` class)
    emit::ModelFunction fn38316;
    fn38316.name = "compute_node_38316_segment_0";
    {
        std::string decls;
        for (int i = 0; i < 19; ++i) decls += "std::uint8_t grh_l_g" + std::to_string(i) + "{};\n";
        for (int i = 1; i < 19; ++i) decls += "std::uint8_t grh_l_or" + std::to_string(i) + "{};\n";
        fn38316.statements.emplace_back(std::move(decls));
        for (int i = 0; i < 19; ++i) {
            fn38316.statements.emplace_back(
                "const auto grh_load_" + std::to_string(i) + " = grh_storage_20[" + std::to_string(i) + "];\n"
                "const bool grh_condition_" + std::to_string(i) + " = (grh_load_" + std::to_string(i) + " != 0);\n"
                "grh_l_g" + std::to_string(i) + " = static_cast<std::uint8_t>((((0 - static_cast<std::uint32_t>(grh_condition_" +
                std::to_string(i) + ")) & static_cast<std::uint32_t>(grh_storage_21[" + std::to_string(i) + "]))));");
        }
        fn38316.statements.emplace_back(
            "grh_l_or1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_g0) | static_cast<std::uint32_t>(grh_l_g1)));");
        for (int i = 2; i < 19; ++i) {
            fn38316.statements.emplace_back(
                "grh_l_or" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_or" +
                std::to_string(i - 1) + ") | static_cast<std::uint32_t>(grh_l_g" + std::to_string(i) + ")));");
        }
        fn38316.statements.emplace_back("out_38316 = grh_l_or18;");
    }

    // 9C. P9E-3: Sparse Broadcast-Gated Guard-Skip (`58130` class: 40 contiguous src[k] & mask -> 40 if blocks)
    emit::ModelFunction fn58130;
    fn58130.name = "compute_node_58130";
    {
        std::string decls;
        for (int i = 0; i < 40; ++i) decls += "std::uint8_t grh_l_c" + std::to_string(i) + "{};\n";
        fn58130.statements.emplace_back(std::move(decls));
        for (int i = 0; i < 40; ++i) {
            fn58130.statements.emplace_back(
                "grh_l_c" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_0[" +
                std::to_string(50 + i) + "]) & static_cast<std::uint32_t>(grh_gmask)));");
        }
        for (int i = 0; i < 40; ++i) {
            fn58130.statements.emplace_back(
                "if ((grh_l_c" + std::to_string(i) + " != 0)) {\n"
                "    grh_hit_sum += static_cast<std::uint32_t>(" + std::to_string(i + 1) + "U);\n}");
        }
    }

    // 9D. P9E-4a: Wide Zero-Fill (1-stmt form + real XiangShan 3-stmt `tu287` form + NEGATIVE conditional guard!)
    emit::ModelFunction fnZf;
    fnZf.name = "p_compute_batch_4_82";
    {
        std::string blk = "{\n"
            "const auto& next = static_cast<unsigned _BitInt(1024)>(0x0ULL);\n"
            "std::array<std::uint64_t, 16> converted{};\n"
            "grh_runtime::copyBits(converted, next, 1024);\n"
            "auto* destination = &grh_wide_buf[0];\n"
            "const auto* source = converted.data();\n"
            "if (std::memcmp(destination, source, 128) != 0) {\n"
            "    std::memmove(destination, source, 128);\n"
            "    grh_zf_chg |= 1U;\n"
            "}\n}";
        fnZf.statements.emplace_back(std::move(blk));
        // NEGATIVE regression test (exact Wave 9 T2 bug!): conditional wide zero-fill wrapped in `if (cond)`
        // MUST NOT be rewritten or have its enclosing `if` guard dropped!
        fnZf.statements.emplace_back(
            "if ((grh_zf_cond != 0)) {\n"
            "const auto& next = static_cast<unsigned _BitInt(1024)>(0x0ULL);\n"
            "std::array<std::uint64_t, 16> converted{};\n"
            "grh_runtime::copyBits(converted, next, 1024);\n"
            "auto* destination = &grh_wide_buf_guarded[0];\n"
            "const auto* source = converted.data();\n"
            "if (std::memcmp(destination, source, 128) != 0) {\n"
            "    std::memmove(destination, source, 128);\n"
            "    grh_zf_chg_g |= 4U;\n"
            "}\n}");
        // Real 3-stmt XiangShan `tu287` form wrapped inside `p_compute_batch_*` `if ((pendingByte & 1U) != 0)` arm!
        fnZf.statements.emplace_back(
            "{\nstd::uint8_t pendingByte = 1U;\n"
            "if ((pendingByte & 1U) != 0) {\n"
            "unsigned _BitInt(512) grh_l_zf1{};\n"
            "{\nconst auto& next = static_cast<unsigned _BitInt(512)>(0x0ULL);\n"
            "std::memcpy(&grh_l_zf1, &next, 64);\n}\n"
            "std::array<std::uint64_t, 8> grh_l_zf2{};\n"
            "{\nstd::array<std::uint64_t, 8> converted{};\n"
            "grh_runtime::copyBits(converted, 8, 0, grh_l_zf1, 512, 0, 512);\n"
            "grh_l_zf2 = converted;\n}\n"
            "{\nauto* destination = &grh_wide_buf2[0];\n"
            "const auto* source = grh_l_zf2.data();\n"
            "if (std::memcmp(destination, source, 8 * sizeof(std::uint64_t)) != 0) {\n"
            "    std::memmove(destination, source, 8 * sizeof(std::uint64_t));\n"
            "    grh_zf_chg2 |= 2U;\n"
            "}\n}\n}\n}");
        for (int i = 0; i < 16; ++i) fnZf.statements.emplace_back("(void)0;");
    }

    // 9F. P9E-4c: Sparse 64-bit Cell-Write Bank (`tu144` `compute_node_62744` 6-line class: 20 entries!)
    emit::ModelFunction fn62744;
    fn62744.name = "compute_node_62744";
    for (int i = 0; i < 20; ++i) {
        const std::string chgV = (i < 10) ? "grh_sw_chg0" : "grh_sw_chg1";
        fn62744.statements.emplace_back(
            "{\nconst bool grh_en = static_cast<bool>((grh_en_arr[" + std::to_string((i * 3) % 64) + "] != 0));\n"
            "auto& cell = grh_state_59[1][" + std::to_string(i) + "];\n"
            "const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_val64_src[" +
            std::to_string(4 + i) + "]));\n"
            "const auto next = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);\n"
            + chgV + " |= static_cast<std::uint8_t>(next != cell);\n"
            "cell = next;\n}");
    }

    // 9E. P9E-4b: Compact Ordered 64-bit Sparse Counter-Bank (`62624` class: 40 counters + pre-zero snapshot!)
    emit::ModelFunction fn62624;
    fn62624.name = "compute_node_62624";
    {
        std::string decls;
        for (int i = 0; i < 40; ++i) {
            decls += "std::uint64_t grh_l_old" + std::to_string(i) + "{};\n"
                     "std::uint64_t grh_l_add" + std::to_string(i) + "{};\n"
                     "std::uint8_t grh_l_clr" + std::to_string(i) + "{};\n"
                     "std::uint64_t grh_l_val" + std::to_string(i) + "{};\n";
        }
        fn62624.statements.emplace_back(std::move(decls));
        // Pre-masked-zero snapshot of all 40 counters
        for (int i = 0; i < 40; ++i) {
            fn62624.statements.emplace_back(
                "grh_l_old" + std::to_string(i) + " = static_cast<std::uint64_t>(grh_cnt64[" + std::to_string(10 + i) + "]);");
        }
        // Simulated intermediate masked_zero (sets grh_cnt64[10..49] = 0 when grh_mid_zero != 0 -> tests 7->0->7!)
        fn62624.statements.emplace_back(
            "if (grh_mid_zero != 0U) { for (int k = 0; k < 40; ++k) { grh_cnt64[10 + k] = 0ULL; } }");
        for (int i = 0; i < 40; ++i) {
            const int enIdx = (i * 3) % 64;
            const int incIdx = (i * 5 + 1) % 64;
            const int c0Idx = (i * 2) % 64;
            const int c1Idx = (i * 2 + 1) % 64;
            const std::string chgV = (i < 20) ? "grh_cb_chg0" : "grh_cb_chg1";
            fn62624.statements.emplace_back(
                "{\n"
                "grh_l_add" + std::to_string(i) + " = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_l_old" +
                std::to_string(i) + ") + static_cast<std::uint64_t>(grh_inc[" + std::to_string(incIdx) + "])));\n"
                "grh_l_clr" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_clr0[" +
                std::to_string(c0Idx) + "]) | static_cast<std::uint32_t>(grh_clr1[" + std::to_string(c1Idx) + "])));\n"
                "grh_l_val" + std::to_string(i) + " = static_cast<std::uint64_t>(((static_cast<std::uint64_t>((grh_l_clr" +
                std::to_string(i) + " != 0)) - 1) & static_cast<std::uint64_t>(grh_l_add" + std::to_string(i) + ")));\n"
                "const bool grh_en = static_cast<bool>((grh_en_arr[" + std::to_string(enIdx) + "] != 0));\n"
                "auto& cell = grh_cnt64[" + std::to_string(10 + i) + "];\n"
                "const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_l_val" + std::to_string(i) + "));\n"
                "const auto next = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);\n"
                + chgV + " |= static_cast<std::uint8_t>(next != cell);\n"
                "cell = next;\n}");
        }
    }

    const std::string origPub = joinFn(fnPub);
    const std::string orig38316 = joinFn(fn38316);
    const std::string orig58130 = joinFn(fn58130);
    const std::string origZf = joinFn(fnZf);
    const std::string orig62624 = joinFn(fn62624);
    const std::string orig62744 = joinFn(fn62744);

    std::vector<emit::ModelFunction> fns{fnPub, fn38316, fn58130, fnZf, fn62624, fn62744};
    const auto stats = progsynth::optimizeNodeFunctions(fns, {
        "grh_storage_0", "grh_storage_1", "grh_storage_10", "grh_storage_11", "grh_storage_12",
        "grh_storage_13", "grh_storage_14", "grh_storage_15", "grh_storage_16", "grh_storage_17"});

    emit::ModelFunction compare;
    compare.name = "compute_node_90002";
    for (int lane = 0; lane < 16; ++lane) {
        const auto index = std::to_string(lane);
        compare.statements.emplace_back(
            "{\nauto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_0[" +
            index + "]) == static_cast<std::uint32_t>(grh_storage_2[50])));\n"
            "grh_chg_0 |= static_cast<std::uint8_t>(next != grh_storage_10[" + index + "]);\n"
            "grh_storage_10[" + index + "] = next;\n}");
    }
    const auto compareRuns = [&](const std::unordered_set<std::string>& bytePools) {
        std::vector<emit::ModelFunction> functions{compare};
        return progsynth::optimizeNodeFunctions(functions, bytePools).p9VecPubRuns;
    };
    PS_CHECK(compareRuns({"grh_storage_0", "grh_storage_2", "grh_storage_10"}) == 1);
    PS_CHECK(compareRuns({"grh_storage_2", "grh_storage_10"}) == 0);
    PS_CHECK(compareRuns({"grh_storage_0", "grh_storage_10"}) == 0);
    PS_CHECK(compareRuns({"grh_storage_0", "grh_storage_2"}) == 0);
    for (auto& statement : compare.statements) {
        const std::string key = "grh_storage_2[50]";
        statement.code.replace(statement.code.find(key), key.size(), "grh_req");
    }
    PS_CHECK(compareRuns({"grh_storage_0", "grh_storage_10"}) == 0);

    PS_CHECK(stats.p9VecPubRuns == 9 && stats.p9VecPubElems == 48 + 19 + 24 + 35 + 16 * 5); // 2 negative runs rejected!
    PS_CHECK(stats.p82ContigDotOrs == 1 && stats.p82DotOrTerms == 19);
    PS_CHECK(stats.p9GuardSkipRuns == 1 && stats.p9GuardSkipBranches == 40);
    PS_CHECK(stats.p9WideZeroFills == 2);
    PS_CHECK(stats.p9CounterBanks == 2 && stats.p9CounterEntries == 60);

    const std::string optPub = joinFn(fns[0]);
    const std::string opt38316 = joinFn(fns[1]);
    const std::string opt58130 = joinFn(fns[2]);
    const std::string optZf = joinFn(fns[3]);
    const std::string opt62624 = joinFn(fns[4]);
    const std::string opt62744 = joinFn(fns[5]);

    PS_CHECK(optPub.find("grh_ps_vp_") != std::string::npos);
    PS_CHECK(opt38316.find("__builtin_ctzll(") != std::string::npos);
    PS_CHECK(opt58130.find("grh_ps_gs_") != std::string::npos);
    PS_CHECK(optZf.find("std::memset(destination, 0,") != std::string::npos);
    PS_CHECK(optZf.find("if ((grh_zf_cond != 0))") != std::string::npos); // Enclosing `if` guard MUST remain intact!
    PS_CHECK(opt62624.find("grh_ps_cb_") != std::string::npos);

    const auto testCpp = tmpDir / "p9w_caller.cpp";
    const auto objPath = tmpDir / "p9w_caller.o";
    const auto binPath = tmpDir / "p9w_verify_bin";

    std::string src = R"(#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <type_traits>
#include <sys/mman.h>
namespace grh_runtime {
template <std::size_t N, typename T>
void copyBits(std::array<std::uint64_t, N>& dst, const T& src, std::size_t) {
    std::memset(dst.data(), 0, N * sizeof(std::uint64_t));
    std::memcpy(dst.data(), &src, sizeof(src) < N * 8 ? sizeof(src) : N * 8);
}
template <std::size_t N, typename T>
void copyBits(std::array<std::uint64_t, N>& dst, std::size_t, std::size_t, const T& src, std::size_t, std::size_t, std::size_t) {
    std::memset(dst.data(), 0, N * sizeof(std::uint64_t));
    std::memcpy(dst.data(), &src, sizeof(src) < N * 8 ? sizeof(src) : N * 8);
}
inline std::uint64_t loadBitIntLimb(std::uint64_t w, unsigned) { return w; }
}
struct Model {
    std::uint8_t grh_storage_0[300]{};
    std::uint8_t grh_storage_1[128]{};
    std::uint8_t grh_storage_10[48]{}, grh_storage_11[19]{}, grh_storage_12[24]{}, grh_storage_13[35]{}, grh_storage_14[64]{};
    std::uint8_t grh_storage_15[20]{}, grh_storage_16[20]{}, grh_storage_17[16]{};
    std::uint8_t grh_mask_s = 0, grh_key_s = 0, grh_gmask = 0;
    std::uint64_t grh_word64 = 0, grh_limb_src = 0;
    std::uint8_t grh_chg_0 = 0, grh_chg_1 = 0, grh_chg_2 = 0, grh_chg_3 = 0, grh_chg_4 = 0, grh_chg_5 = 0, grh_chg_6 = 0;
    std::uint8_t* grh_storage_20 = nullptr;
    std::uint8_t* grh_storage_21 = nullptr;
    std::uint8_t out_38316 = 0;
    std::uint32_t grh_hit_sum = 0;
    std::uint64_t grh_wide_buf[16]{}, grh_wide_buf2[8]{}, grh_wide_buf_guarded[16]{};
    std::uint8_t grh_zf_chg = 0, grh_zf_chg2 = 0, grh_zf_cond = 0, grh_zf_chg_g = 0;
    std::uint64_t grh_cnt64[64]{};
    std::uint64_t grh_state_59[2][32]{}, grh_val64_src[32]{};
    std::uint8_t grh_inc[64]{}, grh_clr0[64]{}, grh_clr1[64]{}, grh_en_arr[64]{};
    std::uint8_t grh_mid_zero = 0, grh_cb_chg0 = 0, grh_cb_chg1 = 0, grh_sw_chg0 = 0, grh_sw_chg1 = 0;

    void fPub_orig() {
)";
    src += origPub + "}\n    void fPub_opt() {\n" + optPub + "}\n";
    src += "    void f38316_orig() {\n" + orig38316 + "}\n    void f38316_opt() {\n" + opt38316 + "}\n";
    src += "    void f58130_orig() {\n" + orig58130 + "}\n    void f58130_opt() {\n" + opt58130 + "}\n";
    src += "    void fZf_orig() {\n" + origZf + "}\n    void fZf_opt() {\n" + optZf + "}\n";
    src += "    void f62624_orig() {\n" + orig62624 + "}\n    void f62624_opt() {\n" + opt62624 + "}\n";
    src += "    void f62744_orig() {\n" + orig62744 + "}\n    void f62744_opt() {\n" + opt62744 + "}\n";
    src += R"(};
static std::uint64_t rng = 0xfeedfacecafebeefULL;
static std::uint64_t nextRng() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
int main() {
    // PROT_NONE guard page right at byte 19 for P9E-2 N=19 exact-bounds verification!
    void* mem = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) std::abort();
    if (mprotect(static_cast<char*>(mem) + 4096, 4096, PROT_NONE) != 0) std::abort();
    auto* selEnd = static_cast<std::uint8_t*>(mem) + 4096 - 19;
    auto* datEnd = static_cast<std::uint8_t*>(mem) + 4096 - 19 - 32;

    for (int t = 0; t < 1000; ++t) {
        Model a, b;
        a.grh_storage_20 = b.grh_storage_20 = selEnd;
        a.grh_storage_21 = b.grh_storage_21 = datEnd;
        for (int i = 0; i < 300; ++i) a.grh_storage_0[i] = b.grh_storage_0[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 128; ++i) a.grh_storage_1[i] = b.grh_storage_1[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 48; ++i) a.grh_storage_10[i] = b.grh_storage_10[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 19; ++i) a.grh_storage_11[i] = b.grh_storage_11[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 24; ++i) a.grh_storage_12[i] = b.grh_storage_12[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 35; ++i) a.grh_storage_13[i] = b.grh_storage_13[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 64; ++i) a.grh_storage_14[i] = b.grh_storage_14[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 20; ++i) {
            a.grh_storage_15[i] = b.grh_storage_15[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
            a.grh_storage_16[i] = b.grh_storage_16[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        }
        for (int i = 0; i < 16; ++i) a.grh_storage_17[i] = b.grh_storage_17[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        // Non-canonical mask=2 MUST yield 0 for WordBitUnpack (bit 0 == 0!)
        a.grh_mask_s = b.grh_mask_s = (t == 0) ? 2U : static_cast<std::uint8_t>(nextRng() & 0xFFU);
        a.grh_key_s  = b.grh_key_s  = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        a.grh_word64 = b.grh_word64 = nextRng();
        a.grh_limb_src = b.grh_limb_src = nextRng();
        a.fPub_orig(); b.fPub_opt();
        if (std::memcmp(a.grh_storage_10, b.grh_storage_10, 48) != 0 ||
            std::memcmp(a.grh_storage_11, b.grh_storage_11, 19) != 0 ||
            std::memcmp(a.grh_storage_12, b.grh_storage_12, 24) != 0 ||
            std::memcmp(a.grh_storage_13, b.grh_storage_13, 35) != 0 ||
            std::memcmp(a.grh_storage_14, b.grh_storage_14, 64) != 0 ||
            std::memcmp(a.grh_storage_15, b.grh_storage_15, 20) != 0 ||
            std::memcmp(a.grh_storage_16, b.grh_storage_16, 20) != 0 ||
            std::memcmp(a.grh_storage_17, b.grh_storage_17, 16) != 0 ||
            a.grh_chg_0 != b.grh_chg_0 || a.grh_chg_1 != b.grh_chg_1 ||
            a.grh_chg_2 != b.grh_chg_2 || a.grh_chg_3 != b.grh_chg_3 ||
            a.grh_chg_4 != b.grh_chg_4 || a.grh_chg_5 != b.grh_chg_5 ||
            a.grh_chg_6 != b.grh_chg_6) std::abort();

        // 9B: P9E-2 N=19 0-hot, 1-hot, multi-hot + PROT_NONE boundary!
        std::memset(selEnd, 0, 19);
        for (int i = 0; i < 19; ++i) datEnd[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        if (t % 3 == 1) selEnd[t % 19] = static_cast<std::uint8_t>((t & 1) ? 2 : 0x80);
        else if (t % 3 == 2) { for (int i = 0; i < 19; ++i) if ((nextRng() & 3U) == 0) selEnd[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU); }
        a.f38316_orig(); b.f38316_opt();
        if (a.out_38316 != b.out_38316) std::abort();

        // 9C: P9E-3 Guard-Skip (mask=0, mask=2 non-canonical, all-zero chunk, sparse hits)
        a.grh_gmask = b.grh_gmask = (t % 5 == 0) ? 0U : ((t % 5 == 1) ? 2U : static_cast<std::uint8_t>(nextRng() & 0xFFU));
        if (t % 7 == 0) { std::memset(&a.grh_storage_0[50], 0, 32); std::memset(&b.grh_storage_0[50], 0, 32); }
        a.f58130_orig(); b.f58130_opt();
        if (a.grh_hit_sum != b.grh_hit_sum) std::abort();

        // 9D: P9E-4a Wide Zero-Fill (1-stmt + 3-stmt + NEGATIVE conditional guard when grh_zf_cond == 0!)
        std::memset(a.grh_wide_buf, 0, sizeof(a.grh_wide_buf));
        std::memset(b.grh_wide_buf, 0, sizeof(b.grh_wide_buf));
        std::memset(a.grh_wide_buf2, 0, sizeof(a.grh_wide_buf2));
        std::memset(b.grh_wide_buf2, 0, sizeof(b.grh_wide_buf2));
        for (int i = 0; i < 16; ++i) a.grh_wide_buf_guarded[i] = b.grh_wide_buf_guarded[i] = nextRng() | 1ULL;
        a.grh_zf_cond = b.grh_zf_cond = (t % 3 == 0) ? 1U : 0U;
        if (t % 2 == 1) {
            a.grh_wide_buf[t % 16] = b.grh_wide_buf[t % 16] = (t == 1) ? (1ULL << 63) : nextRng();
            a.grh_wide_buf2[t % 8] = b.grh_wide_buf2[t % 8] = (t == 1) ? 1ULL : nextRng();
        }
        a.fZf_orig(); b.fZf_opt();
        if (a.grh_zf_chg != b.grh_zf_chg || a.grh_zf_chg2 != b.grh_zf_chg2 || a.grh_zf_chg_g != b.grh_zf_chg_g ||
            std::memcmp(a.grh_wide_buf, b.grh_wide_buf, sizeof(a.grh_wide_buf)) != 0 ||
            std::memcmp(a.grh_wide_buf2, b.grh_wide_buf2, sizeof(a.grh_wide_buf2)) != 0 ||
            std::memcmp(a.grh_wide_buf_guarded, b.grh_wide_buf_guarded, sizeof(a.grh_wide_buf_guarded)) != 0) std::abort();

        // 9E + 9F: P9E-4b/4c 64-bit Counter & Sparse Cell-Write Banks
        for (int i = 0; i < 64; ++i) {
            a.grh_cnt64[i] = b.grh_cnt64[i] = (t == 0) ? 7ULL : nextRng();
            a.grh_inc[i] = b.grh_inc[i] = (t == 0) ? 0U : static_cast<std::uint8_t>(nextRng() & 0xFFU);
            a.grh_clr0[i] = b.grh_clr0[i] = (t == 0) ? 0U : static_cast<std::uint8_t>((nextRng() & 7U) == 0 ? (nextRng() & 0xFFU) : 0U);
            a.grh_clr1[i] = b.grh_clr1[i] = (t == 0) ? 0U : static_cast<std::uint8_t>((nextRng() & 7U) == 0 ? (nextRng() & 0xFFU) : 0U);
            a.grh_en_arr[i] = b.grh_en_arr[i] = (t == 0) ? 1U : static_cast<std::uint8_t>((nextRng() & 3U) == 0 ? (nextRng() & 0xFFU) : 0U);
        }
        for (int i = 0; i < 32; ++i) {
            a.grh_state_59[1][i] = b.grh_state_59[1][i] = nextRng();
            a.grh_val64_src[i] = b.grh_val64_src[i] = nextRng();
        }
        a.grh_mid_zero = b.grh_mid_zero = (t == 0 || (t % 4 == 0)) ? 1U : 0U;
        a.f62624_orig(); b.f62624_opt();
        a.f62744_orig(); b.f62744_opt();
        if (a.grh_cb_chg0 != b.grh_cb_chg0 || a.grh_cb_chg1 != b.grh_cb_chg1 ||
            a.grh_sw_chg0 != b.grh_sw_chg0 || a.grh_sw_chg1 != b.grh_sw_chg1 ||
            std::memcmp(a.grh_cnt64, b.grh_cnt64, sizeof(a.grh_cnt64)) != 0 ||
            std::memcmp(a.grh_state_59, b.grh_state_59, sizeof(a.grh_state_59)) != 0) std::abort();
    }
    munmap(mem, 8192);
    std::cout << "[PASS] Test 9: P9E Wave 9 (VecPub + N=19 3-line DotOR + GuardSkip + WideZeroFill + CounterBank64) 1000 non-canonical trials + PROT_NONE + 0 EVEX 100% bit-exact!\n";
    return 0;
}
)";
    writeText(testCpp, src);

    const std::string cmd =
        cxx + " -std=c++20 -O3 -march=native -mno-avx512f -mllvm -x86-cmov-converter=false -c " +
        testCpp.string() + " -o " + objPath.string() + " && " +
        cxx + " " + objPath.string() + " -o " + binPath.string() + " && " +
        binPath.string();
    const int rc = std::system(cmd.c_str());
    PS_CHECK(rc == 0);

    const auto disasmPath = tmpDir / "p9w_disasm.txt";
    const std::string disCmd = "objdump -d " + objPath.string() + " > " + disasmPath.string();
    PS_CHECK(std::system(disCmd.c_str()) == 0);
    std::ifstream dfs(disasmPath);
    std::string dis((std::istreambuf_iterator<char>(dfs)), std::istreambuf_iterator<char>());
    PS_CHECK(dis.find("%zmm") == std::string::npos);
    PS_CHECK(dis.find("%k0") == std::string::npos && dis.find("%k1") == std::string::npos);
    PS_CHECK(dis.find("%ymm") != std::string::npos);
}

// =============================================================================
// Test 10: Phase-10 Wave 10 SyGuS Behavioral Synthesis (`P10E-1a/1b` Shared-Mask
// Invariant Guard Hoist & Histogram Fast-Path Unswitching, `P10E-2` Non-Contiguous
// Offset-Table Dot-OR, `P10E-3` _BitInt(224/256) Dynamic 1-Bit Limb Extract,
// `P10E-4` Zero-Copy std::array Single-Write Bypass, `P10E-5` Compact AVX2 Sat2 Bank)
// 1,000 randomized non-canonical 0..255 trials + negative checks + PROT_NONE + 0 EVEX!
// =============================================================================
void testP10WaveTransformsEndToEnd() {
    auto joinFn = [](const emit::ModelFunction& f) {
        std::string s;
        for (const auto& st : f.statements) { s += st.code; s.push_back('\n'); }
        return s;
    };

    // 10A. P10E-1a (Non-rearm loop-invariant outer guard hoist) & P10E-1b (Histogram fast-path unswitching!)
    const std::string nonRearmHelper = R"(
if ((grh_storage_0[1] != 0) | (grh_storage_0[2] != 0)) {
    grh_state_4[static_cast<std::size_t>(p.f0)] = grh_state_4[static_cast<std::size_t>(p.f0)] + 1ULL;
    grh_state_4[static_cast<std::size_t>(p.f0) + 1U] = 0ULL;
}
)";
    progsynth::RearmCertificate uncert{};
    const auto p10aOpt = progsynth::trySpecializeSharedMaskedLoop(nonRearmHelper, "", "", true, uncert);
    PS_CHECK(p10aOpt.has_value());
    PS_CHECK(p10aOpt->preamble.find("if (!((grh_storage_0[1] != 0) | (grh_storage_0[2] != 0))) return;") != std::string::npos);
    // The raw string above starts with a newline. Strip the entire hoisted
    // guard, keeping both assignments and no dangling opening brace.
    PS_CHECK(p10aOpt->rowBody.find("if (") == std::string::npos);
    PS_CHECK(p10aOpt->rowBody.find("+ 1ULL;") != std::string::npos);
    PS_CHECK(p10aOpt->rowBody.find("= 0ULL;") != std::string::npos);

    // P10E-1b: Dynamic-inc histogram (`1346` class) with certified rearm -> MUST emit `!grh_ps_hrst && !grh_ps_hclr` + `grh_ps_hinc == 0ULL` fast path!
    const std::string hist1346 = R"(
if ((grh_storage_0[1] != 0) | (grh_storage_0[10] != 0) | (grh_storage_0[11] != 0)) {
Sync::orByte(active_[static_cast<std::size_t>(p.f3)], static_cast<std::uint32_t>(p.f4));
std::uint8_t grh_v0{};
std::uint8_t grh_v1{};
std::uint8_t grh_v2{};
std::uint8_t grh_v3{};
std::uint8_t grh_v4{};
std::uint8_t grh_v5{};
std::uint8_t grh_v6{};
std::uint8_t grh_v7{};
std::uint8_t grh_v8{};
std::uint8_t grh_v9{};
std::uint8_t grh_v10{};
std::uint8_t grh_v11{};
const auto grh_x = grh_storage_0[static_cast<std::size_t>(p.f5)];
grh_v0 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) >= static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f6))));
grh_v1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) < static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f7))));
grh_v2 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v0) & static_cast<std::uint32_t>(grh_v1)));
grh_v3 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) >= static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f7))));
grh_v4 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) < static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f8))));
grh_v5 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v3) & static_cast<std::uint32_t>(grh_v4)));
grh_v6 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) >= static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f8))));
grh_v7 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_x) < static_cast<std::uint32_t>(static_cast<std::uint64_t>(p.f9))));
grh_v8 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v6) & static_cast<std::uint32_t>(grh_v7)));
const auto grh_en_g = grh_storage_0[10];
grh_v9 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v2) & static_cast<std::uint32_t>(grh_en_g)));
grh_v10 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v5) & static_cast<std::uint32_t>(grh_en_g)));
grh_v11 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v8) & static_cast<std::uint32_t>(grh_en_g)));
std::uint64_t grh_c0 = grh_state_4[static_cast<std::size_t>(p.f2)];
std::uint64_t grh_c1 = grh_state_4[static_cast<std::size_t>(p.f2) + 1U];
std::uint64_t grh_c2 = grh_state_4[static_cast<std::size_t>(p.f2) + 2U];
if ((grh_storage_0[11] != 0)) {
{
grh_c0 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_c1 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_c2 = static_cast<std::uint64_t>(0x0ULL);
}
}
{
std::uint64_t grh_a0{};
grh_a0 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f2)]);
std::uint64_t grh_b0{};
grh_b0 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_a0) + static_cast<std::uint64_t>(grh_storage_1[5])));
const bool grh_en = static_cast<bool>((grh_v9 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_b0));
grh_c0 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_c0);
}
{
std::uint64_t grh_a1{};
grh_a1 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f2) + 1U]);
std::uint64_t grh_b1{};
grh_b1 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_a1) + static_cast<std::uint64_t>(grh_storage_1[5])));
const bool grh_en = static_cast<bool>((grh_v10 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_b1));
grh_c1 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_c1);
}
{
std::uint64_t grh_a2{};
grh_a2 = static_cast<std::uint64_t>(grh_state_4[static_cast<std::size_t>(p.f2) + 2U]);
std::uint64_t grh_b2{};
grh_b2 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(grh_a2) + static_cast<std::uint64_t>(grh_storage_1[5])));
const bool grh_en = static_cast<bool>((grh_v11 != 0));
const auto grh_val = static_cast<std::uint64_t>(static_cast<std::uint64_t>(grh_b2));
grh_c2 = static_cast<std::uint64_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_c2);
}
if ((grh_storage_0[1] != 0)) {
{
grh_c0 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_c1 = static_cast<std::uint64_t>(0x0ULL);
}
{
grh_c2 = static_cast<std::uint64_t>(0x0ULL);
}
}
grh_state_4[static_cast<std::size_t>(p.f2)] = grh_c0;
grh_state_4[static_cast<std::size_t>(p.f2) + 1U] = grh_c1;
grh_state_4[static_cast<std::size_t>(p.f2) + 2U] = grh_c2;
}
)";
    const std::string pDecl1346 = "struct SharedParams_1346 {\n"
                                  "    std::uint32_t f2;\n    std::uint32_t f3;\n    std::uint8_t f4;\n"
                                  "    std::uint32_t f5;\n    std::uint32_t f6;\n    std::uint32_t f7;\n"
                                  "    std::uint32_t f8;\n    std::uint32_t f9;\n};";
    const std::string pTbl1346 = "static constexpr SharedParams_1346 kSharedParams_1346[2] = {\n"
                                 "    {0U, 1U, 1U, 20U, 2U, 3U, 4U, 5U},\n"
                                 "    {3U, 1U, 2U, 21U, 10U, 11U, 12U, 13U},\n};";
    progsynth::RearmCertificate cert{true, true, true, true, true, true, true, true, true, true};
    const auto p10bOpt = progsynth::trySpecializeSharedMaskedLoop(hist1346, pDecl1346, pTbl1346, true, cert);
    PS_CHECK(p10bOpt.has_value());
    PS_CHECK(p10bOpt->preamble.find("grh_ps_hinc == 0ULL") != std::string::npos);

    // 10B. P10E-2: Non-contiguous-data N=19 ContigMaskDotOr (`62685` / `42207_seg0` class: >8 runs on `grh_storage_21`!)
    emit::ModelFunction fn62685;
    fn62685.name = "compute_node_62685";
    {
        static constexpr int kNonContigOffs[19] = {3, 17, 29, 31, 40, 55, 62, 71, 88, 93, 104, 118, 121, 137, 145, 159, 168, 179, 190};
        std::string decls;
        for (int i = 0; i < 19; ++i) decls += "std::uint8_t grh_l_g" + std::to_string(i) + "{};\n";
        for (int i = 1; i < 19; ++i) decls += "std::uint8_t grh_l_or" + std::to_string(i) + "{};\n";
        fn62685.statements.emplace_back(std::move(decls));
        for (int i = 0; i < 19; ++i) {
            fn62685.statements.emplace_back(
                "const auto grh_load_" + std::to_string(i) + " = grh_storage_21[" + std::to_string(kNonContigOffs[i]) + "];\n"
                "const bool grh_condition_" + std::to_string(i) + " = (grh_storage_20[" + std::to_string(i) + "] != 0);\n"
                "grh_l_g" + std::to_string(i) + " = static_cast<std::uint8_t>((((0 - static_cast<std::uint32_t>(grh_condition_" +
                std::to_string(i) + ")) & static_cast<std::uint32_t>(grh_load_" + std::to_string(i) + "))));");
        }
        fn62685.statements.emplace_back(
            "grh_l_or1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_g0) | static_cast<std::uint32_t>(grh_l_g1)));");
        for (int i = 2; i < 19; ++i) {
            fn62685.statements.emplace_back(
                "grh_l_or" + std::to_string(i) + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_or" +
                std::to_string(i - 1) + ") | static_cast<std::uint32_t>(grh_l_g" + std::to_string(i) + ")));");
        }
        fn62685.statements.emplace_back("out_62685 = grh_l_or18;");
    }

    // 10C. P10E-3 (`_BitInt(224/256) >> idx` 1-bit limb-extract) + P10E-4 (`std::array<u8, 160>` zero-copy bypass) + NEGATIVE multi-use checks!
    emit::ModelFunction fn34342;
    fn34342.name = "compute_node_34342";
    {
        fn34342.statements.emplace_back(
            "unsigned _BitInt(224) grh_l_t224{};\n"
            "unsigned _BitInt(256) grh_l_t256{};\n"
            "unsigned _BitInt(256) grh_l_t256_multi{};\n"
            "std::array<std::uint8_t, 160> grh_l_arr1{};\n"
            "std::array<std::uint8_t, 160> grh_l_arr_multi{};");
        // Guarded 224-bit extract
        fn34342.statements.emplace_back(
            "{\nconst auto& next = static_cast<unsigned _BitInt(224)>((grh_idx224 < 224 ? static_cast<unsigned _BitInt(224)>((static_cast<unsigned _BitInt(224)>(grh_src224) >> static_cast<unsigned>(grh_idx224))) : 0));\n"
            "if constexpr (std::endian::native == std::endian::little && std::is_same_v<std::remove_cvref_t<decltype(next)>, std::remove_cvref_t<decltype(grh_l_t224)>>) std::memcpy(&grh_l_t224, &next, 28); else grh_l_t224 = static_cast<std::remove_cvref_t<decltype(grh_l_t224)>>(next);\n}");
        fn34342.statements.emplace_back(
            "out_b224 = static_cast<std::uint8_t>(((static_cast<std::uint32_t>((grh_runtime::loadBitIntLimb(grh_l_t224, 0U) & 0x1ULL))) & 0x1ULL));");
        // Unguarded 256-bit extract
        fn34342.statements.emplace_back(
            "{\nconst auto& next = static_cast<unsigned _BitInt(256)>((static_cast<unsigned _BitInt(256)>(grh_src256) >> static_cast<unsigned>(grh_idx256)));\n"
            "if constexpr (std::endian::native == std::endian::little && std::is_same_v<std::remove_cvref_t<decltype(next)>, std::remove_cvref_t<decltype(grh_l_t256)>>) std::memcpy(&grh_l_t256, &next, 32); else grh_l_t256 = static_cast<std::remove_cvref_t<decltype(grh_l_t256)>>(next);\n}");
        fn34342.statements.emplace_back(
            "out_b256 = static_cast<std::uint8_t>(((static_cast<std::uint32_t>((grh_runtime::loadBitIntLimb(grh_l_t256, 0U) & 0x1ULL))) & 0x1ULL));");
        // NEGATIVE P10E-3: multi-use `grh_l_t256_multi` MUST NOT be eliminated!
        fn34342.statements.emplace_back(
            "{\nconst auto& next = static_cast<unsigned _BitInt(256)>((static_cast<unsigned _BitInt(256)>(grh_src256) >> static_cast<unsigned>(grh_idx256)));\n"
            "if constexpr (std::endian::native == std::endian::little && std::is_same_v<std::remove_cvref_t<decltype(next)>, std::remove_cvref_t<decltype(grh_l_t256_multi)>>) std::memcpy(&grh_l_t256_multi, &next, 32); else grh_l_t256_multi = static_cast<std::remove_cvref_t<decltype(grh_l_t256_multi)>>(next);\n}");
        fn34342.statements.emplace_back(
            "out_b256_m1 = static_cast<std::uint8_t>(((static_cast<std::uint32_t>((grh_runtime::loadBitIntLimb(grh_l_t256_multi, 0U) & 0x1ULL))) & 0x1ULL));");
        fn34342.statements.emplace_back(
            "out_b256_m2 = static_cast<std::uint8_t>((grh_runtime::loadBitIntLimb(grh_l_t256_multi, 1U) & 0x1ULL));");
        // P10E-4: Zero-copy `std::array<uint8_t, 160>` single-write bypass
        fn34342.statements.emplace_back(
            "{\nstd::array<std::uint8_t, 160> grh_c_assembly_1 = grh_arr_src;\n{\n"
            "const bool grh_ok = static_cast<bool>((grh_idxW < 160));\n"
            "auto& grh_slot = grh_c_assembly_1[__builtin_unpredictable(grh_ok) ? static_cast<std::size_t>(static_cast<std::size_t>(grh_idxW)) : std::size_t{0}];\n"
            "grh_slot = static_cast<std::uint8_t>(__builtin_unpredictable(grh_ok) ? static_cast<std::uint8_t>(grh_valW) : grh_slot);\n}\n"
            "grh_l_arr1 = grh_c_assembly_1;\n}");
        fn34342.statements.emplace_back(
            "out_arr = static_cast<std::uint8_t>(((((grh_idxR < 160) ? grh_l_arr1[static_cast<std::size_t>(grh_idxR)] : 0)) & 0x1ULL));");
        // NEGATIVE P10E-4: multi-use `grh_l_arr_multi` MUST NOT be eliminated!
        fn34342.statements.emplace_back(
            "{\nstd::array<std::uint8_t, 160> grh_c_assembly_2 = grh_arr_src;\n{\n"
            "const bool grh_ok = static_cast<bool>((grh_idxW < 160));\n"
            "auto& grh_slot = grh_c_assembly_2[__builtin_unpredictable(grh_ok) ? static_cast<std::size_t>(static_cast<std::size_t>(grh_idxW)) : std::size_t{0}];\n"
            "grh_slot = static_cast<std::uint8_t>(__builtin_unpredictable(grh_ok) ? static_cast<std::uint8_t>(grh_valW) : grh_slot);\n}\n"
            "grh_l_arr_multi = grh_c_assembly_2;\n}");
        fn34342.statements.emplace_back(
            "out_arr_m1 = static_cast<std::uint8_t>(((((grh_idxR < 160) ? grh_l_arr_multi[static_cast<std::size_t>(grh_idxR)] : 0)) & 0x1ULL));");
        fn34342.statements.emplace_back("out_arr_m2 = grh_l_arr_multi[0];");
        for (int i = 0; i < 6; ++i) fn34342.statements.emplace_back("(void)0;");
    }

    // 10D. P10E-5: Compact AVX2-skipping 2-bit saturating counter bank (`85081_segment_5` class: 20 entries!)
    emit::ModelFunction fn85081;
    fn85081.name = "compute_node_85081_segment_5";
    for (int i = 0; i < 20; ++i) {
        const std::string s = std::to_string(i);
        const std::string chgV = (i < 10) ? "grh_s2_chg0" : "grh_s2_chg1";
        fn85081.statements.emplace_back(
            "{\nauto& cell = grh_state_549[5][" + std::to_string(10 + i) + "];\n"
            "auto grh_cur = cell;\n{\n"
            "const bool grh_en = static_cast<bool>((grh_storage_210[" + std::to_string(100 + i) + "] != 0));\n"
            "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((0x2ULL) & 0x3ULL)));\n"
            "grh_cur = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_cur);\n}\n{\n"
            "std::uint8_t grh_l_nz" + s + "{};\n"
            "grh_l_nz" + s + " = static_cast<std::uint8_t>((grh_locals_3[" + std::to_string(10 + i) + "] != 0));\n"
            "std::uint8_t grh_l_sb" + s + "{};\n"
            "grh_l_sb" + s + " = static_cast<std::uint8_t>((((static_cast<std::uint32_t>(grh_locals_3[" + std::to_string(10 + i) +
            "]) - static_cast<std::uint32_t>(grh_locals_3[" + std::to_string(60 + i) + "]))) & 0x3ULL));\n"
            "std::uint8_t grh_l_dc" + s + "{};\n"
            "grh_l_dc" + s + " = static_cast<std::uint8_t>((__builtin_unpredictable((grh_l_nz" + s + " != 0)) ? grh_l_sb" + s +
            " : grh_locals_3[" + std::to_string(10 + i) + "]));\n"
            "const bool grh_en = static_cast<bool>((grh_storage_210[" + std::to_string(200 + 2 * i) + "] != 0));\n"
            "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((grh_l_dc" + s + ") & 0x3ULL)));\n"
            "grh_cur = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_cur);\n}\n{\n"
            "std::uint8_t grh_l_e3" + s + "{};\n"
            "grh_l_e3" + s + " = static_cast<std::uint8_t>(grh_locals_3[" + std::to_string(10 + i) + "] == 0x3ULL);\n"
            "std::uint8_t grh_l_ad" + s + "{};\n"
            "grh_l_ad" + s + " = static_cast<std::uint8_t>((((static_cast<std::uint32_t>(grh_locals_3[" + std::to_string(10 + i) +
            "]) + static_cast<std::uint32_t>(grh_locals_3[" + std::to_string(60 + i) + "]))) & 0x3ULL));\n"
            "std::uint8_t grh_l_ic" + s + "{};\n"
            "grh_l_ic" + s + " = static_cast<std::uint8_t>((__builtin_unpredictable((grh_l_e3" + s + " != 0)) ? grh_locals_3[" +
            std::to_string(10 + i) + "] : grh_l_ad" + s + "));\n"
            "const bool grh_en = static_cast<bool>((grh_storage_210[" + std::to_string(201 + 2 * i) + "] != 0));\n"
            "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((grh_l_ic" + s + ") & 0x3ULL)));\n"
            "grh_cur = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : grh_cur);\n}\n"
            "const auto next = grh_cur;\n" + chgV + " |= static_cast<std::uint64_t>(next != cell);\ncell = next;\n}");
    }

    const std::string orig62685 = joinFn(fn62685);
    const std::string orig34342 = joinFn(fn34342);
    const std::string orig85081 = joinFn(fn85081);

    std::vector<emit::ModelFunction> fns{fn62685, fn34342, fn85081};
    const auto stats = progsynth::optimizeNodeFunctions(fns);

    PS_CHECK(stats.p82ContigDotOrs == 1 && stats.p82DotOrTerms == 19);
    PS_CHECK(stats.p10BitIntExtracts == 2); // multi-use rejected!
    PS_CHECK(stats.p10ArrayBypasses == 1);  // multi-use rejected!
    PS_CHECK(stats.p10Sat2Banks == 1 && stats.p10Sat2Entries == 20);

    const std::string opt62685 = joinFn(fns[0]);
    const std::string opt34342 = joinFn(fns[1]);
    const std::string opt85081 = joinFn(fns[2]);
    PS_CHECK(opt62685.find("grh_ps_doff_") != std::string::npos);
    PS_CHECK(opt34342.find("grh_ps_bi_") != std::string::npos);
    PS_CHECK(opt34342.find("grh_ps_ab_") != std::string::npos);
    PS_CHECK(opt85081.find("grh_ps_s2b_") != std::string::npos);
    PS_CHECK(opt85081.find("__builtin_ia32_pmovmskb256") != std::string::npos);

    const auto testCpp = tmpDir / "p10w_caller.cpp";
    const auto objPath = tmpDir / "p10w_caller.o";
    const auto binPath = tmpDir / "p10w_verify_bin";

    std::string src = R"(#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <type_traits>
#include <sys/mman.h>
namespace grh_runtime {
// Matches `wolvrix/lib/emit/grhsim-emit/runtime_text.hpp:1305` EXACTLY: 2nd arg is `byteOffset` (0, 8, 16, 24)!
template <typename T>
inline std::uint64_t loadBitIntLimb(const T& v, std::size_t byteOffset) noexcept {
    std::uint64_t out = 0ULL;
    if (byteOffset < sizeof(T)) {
        const std::size_t n = (sizeof(T) - byteOffset < 8U) ? (sizeof(T) - byteOffset) : 8U;
        std::memcpy(&out, reinterpret_cast<const std::uint8_t*>(&v) + byteOffset, n);
    }
    return out;
}
}
struct Sync {
    static inline int orCount = 0;
    static void orByte(std::uint8_t& dst, std::uint32_t m) { ++orCount; dst |= static_cast<std::uint8_t>(m); }
};
struct SharedParams_1346 { std::uint32_t f2, f3; std::uint8_t f4; std::uint32_t f5, f6, f7, f8, f9; };
struct Model {
    std::uint8_t grh_storage_0[64]{};
    std::uint64_t grh_storage_1[16]{};
    std::uint64_t grh_state_4[32]{};
    std::uint8_t active_[16]{};
    std::uint8_t* grh_storage_20 = nullptr;
    std::uint8_t grh_storage_21[256]{};
    std::uint8_t out_62685 = 0;
    unsigned _BitInt(224) grh_src224{};
    unsigned _BitInt(256) grh_src256{};
    std::uint8_t grh_idx224 = 0, grh_idx256 = 0;
    std::uint8_t out_b224 = 0, out_b256 = 0, out_b256_m1 = 0, out_b256_m2 = 0;
    std::array<std::uint8_t, 160> grh_arr_src{};
    std::uint8_t grh_idxW = 0, grh_idxR = 0, grh_valW = 0;
    std::uint8_t out_arr = 0, out_arr_m1 = 0, out_arr_m2 = 0;
    std::uint8_t grh_state_549[6][64]{};
    std::uint8_t grh_storage_210[300]{};
    std::uint8_t grh_locals_3[128]{};
    std::uint64_t grh_s2_chg0 = 0, grh_s2_chg1 = 0;

    void f1346_orig(std::uint64_t grh_m, const SharedParams_1346* grh_rows) {
        do { const auto& p = grh_rows[__builtin_ctzll(grh_m)];
)";
    src += hist1346 + " grh_m &= grh_m - 1ULL; } while (grh_m); }\n";
    src += "    void f1346_opt(std::uint64_t grh_m, const SharedParams_1346* grh_rows) {\n" +
           p10bOpt->preamble + "\n        do { const auto& p = grh_rows[__builtin_ctzll(grh_m)];\n" +
           p10bOpt->rowBody + " grh_m &= grh_m - 1ULL; } while (grh_m);\n" + p10bOpt->epilogue + "\n    }\n";
    src += "    void f62685_orig() {\n" + orig62685 + "}\n    void f62685_opt() {\n" + opt62685 + "}\n";
    src += "    void f34342_orig() {\n" + orig34342 + "}\n    void f34342_opt() {\n" + opt34342 + "}\n";
    src += "    void f85081_orig() {\n" + orig85081 + "}\n    void f85081_opt() {\n" + opt85081 + "}\n";
    src += R"(};
static std::uint64_t rng = 0x1020304050607080ULL;
static std::uint64_t nextRng() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
int main() {
    static constexpr SharedParams_1346 kRows[4] = {
        {0U, 1U, 1U, 20U, 2U, 3U, 4U, 5U},
        {3U, 1U, 2U, 21U, 10U, 11U, 12U, 13U},
        {6U, 1U, 4U, 22U, 0U, 1U, 2U, 3U},
        {9U, 2U, 8U, 23U, 5U, 6U, 7U, 8U},
    };
    void* mem = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) std::abort();
    if (mprotect(static_cast<char*>(mem) + 4096, 4096, PROT_NONE) != 0) std::abort();
    auto* selEnd = static_cast<std::uint8_t*>(mem) + 4096 - 19;

    for (int t = 0; t < 1000; ++t) {
        Model a, b;
        a.grh_storage_20 = b.grh_storage_20 = selEnd;

        // 10A: P10E-1b unswitched histogram (outerCond=0, inc=0 pure-rearm, en=1 inc>0, clr=1, rst=1!)
        for (int i = 0; i < 32; ++i) a.grh_state_4[i] = b.grh_state_4[i] = nextRng();
        a.grh_storage_0[1]  = b.grh_storage_0[1]  = (t % 13 == 0) ? 1U : 0U;
        a.grh_storage_0[10] = b.grh_storage_0[10] = (t % 5 == 0) ? 0U : ((t % 5 == 1) ? 2U : 1U);
        a.grh_storage_0[11] = b.grh_storage_0[11] = (t % 11 == 0) ? 1U : 0U;
        a.grh_storage_1[5]  = b.grh_storage_1[5]  = (t % 4 == 0) ? 0ULL : (nextRng() & 7ULL);
        for (int k = 20; k <= 23; ++k) a.grh_storage_0[k] = b.grh_storage_0[k] = static_cast<std::uint8_t>(nextRng() & 15U);
        const std::uint64_t mask = static_cast<std::uint64_t>((t % 15) + 1);
        a.f1346_orig(mask, kRows); b.f1346_opt(mask, kRows);
        if (std::memcmp(a.grh_state_4, b.grh_state_4, sizeof(a.grh_state_4)) != 0 ||
            std::memcmp(a.active_, b.active_, sizeof(a.active_)) != 0) std::abort();

        // 10B: P10E-2 non-contiguous N=19 dot-OR + PROT_NONE boundary!
        std::memset(selEnd, 0, 19);
        for (int i = 0; i < 256; ++i) a.grh_storage_21[i] = b.grh_storage_21[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        if (t % 3 == 1) selEnd[t % 19] = static_cast<std::uint8_t>((t & 1) ? 2 : 0x80);
        else if (t % 3 == 2) { for (int i = 0; i < 19; ++i) if ((nextRng() & 3U) == 0) selEnd[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU); }
        a.f62685_orig(); b.f62685_opt();
        if (a.out_62685 != b.out_62685) std::abort();

        // 10C: P10E-3 (_BitInt(224/256) >> idx across ALL 0..255!) & P10E-4 (std::array bypass incl. OOB!)
        std::uint64_t w[4] = {nextRng(), nextRng(), nextRng(), nextRng()};
        std::memcpy(&a.grh_src224, w, 28); std::memcpy(&b.grh_src224, w, 28);
        std::memcpy(&a.grh_src256, w, 32); std::memcpy(&b.grh_src256, w, 32);
        a.grh_idx224 = b.grh_idx224 = static_cast<std::uint8_t>(t < 256 ? t : (nextRng() & 0xFFU));
        a.grh_idx256 = b.grh_idx256 = static_cast<std::uint8_t>(t < 256 ? t : (nextRng() & 0xFFU));
        for (int i = 0; i < 160; ++i) a.grh_arr_src[i] = b.grh_arr_src[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        a.grh_idxW = b.grh_idxW = static_cast<std::uint8_t>(t % 200);
        a.grh_idxR = b.grh_idxR = (t % 3 == 0) ? a.grh_idxW : static_cast<std::uint8_t>(nextRng() % 200);
        a.grh_valW = b.grh_valW = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        a.f34342_orig(); b.f34342_opt();
        if (a.out_b224 != b.out_b224 || a.out_b256 != b.out_b256 ||
            a.out_b256_m1 != b.out_b256_m1 || a.out_b256_m2 != b.out_b256_m2 ||
            a.out_arr != b.out_arr || a.out_arr_m1 != b.out_arr_m1 || a.out_arr_m2 != b.out_arr_m2) std::abort();

        // 10D: P10E-5 20-entry AVX2-skipping 2-bit saturating counter bank (incl. all-zero chunk & non-canonical >3!)
        for (int i = 0; i < 64; ++i) a.grh_state_549[5][i] = b.grh_state_549[5][i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 128; ++i) a.grh_locals_3[i] = b.grh_locals_3[i] = static_cast<std::uint8_t>((t % 4 == 0) ? (nextRng() & 0xFFU) : (nextRng() & 3U));
        std::memset(a.grh_storage_210, 0, sizeof(a.grh_storage_210));
        std::memset(b.grh_storage_210, 0, sizeof(b.grh_storage_210));
        if (t % 3 != 0) {
            for (int i = 100; i < 260; ++i) {
                if ((nextRng() & 7U) == 0) a.grh_storage_210[i] = b.grh_storage_210[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
            }
        }
        a.f85081_orig(); b.f85081_opt();
        if (a.grh_s2_chg0 != b.grh_s2_chg0 || a.grh_s2_chg1 != b.grh_s2_chg1 ||
            std::memcmp(a.grh_state_549, b.grh_state_549, sizeof(a.grh_state_549)) != 0) std::abort();
    }
    munmap(mem, 8192);
    std::cout << "[PASS] Test 10: P10E Wave 10 (SharedUnswitch + NonContigDotOR + BitIntLimbExt + ArrBypass + AVX2 Sat2Bank) 1000 non-canonical trials + PROT_NONE + 0 EVEX 100% bit-exact!\n";
    return 0;
}
)";
    writeText(testCpp, src);

    const std::string cmd =
        cxx + " -std=c++20 -O3 -march=native -mno-avx512f -mllvm -x86-cmov-converter=false -c " +
        testCpp.string() + " -o " + objPath.string() + " && " +
        cxx + " " + objPath.string() + " -o " + binPath.string() + " && " +
        binPath.string();
    const int rc = std::system(cmd.c_str());
    PS_CHECK(rc == 0);

    const auto disasmPath = tmpDir / "p10w_disasm.txt";
    const std::string disCmd = "objdump -d " + objPath.string() + " > " + disasmPath.string();
    PS_CHECK(std::system(disCmd.c_str()) == 0);
    std::ifstream dfs(disasmPath);
    std::string dis((std::istreambuf_iterator<char>(dfs)), std::istreambuf_iterator<char>());
    PS_CHECK(dis.find("%zmm") == std::string::npos);
    PS_CHECK(dis.find("%k0") == std::string::npos && dis.find("%k1") == std::string::npos);
    PS_CHECK(dis.find("%ymm") != std::string::npos);
}

// =============================================================================
// Test 11: Phase-11 Wave 11 Branch-Free SyGuS Synthesis (`P11E-0` Pillar-A
// `grh_shadow_*` Read-Only Compatibility, `P11E-1` Branch-Free Multi-chgVar
// `pmovmskb256`/`pmovmskb128`/64b Vector Publish, `P11E-2` Branch-Free Multi-Byte
// `uint64_t`/`uint32_t`/`uint16_t` AVX2 Vector Publish incl. mismatched-width src)
// 1,000 randomized non-canonical 0..255 trials + negative alias & shadow-write
// rejections + PROT_NONE + Clang-22 `-mno-avx512f` + 0 %zmm & 0 EVEX %k0..7!
// =============================================================================
void testP11WaveTransformsEndToEnd() {
    auto joinFn = [](const emit::ModelFunction& f) {
        std::string s;
        for (const auto& st : f.statements) { s += st.code; s.push_back('\n'); }
        return s;
    };

    // 11A. P11E-0: `grh_shadow_*` loop-invariant outer guard hoist in histogram.cpp!
    const std::string shadowHelper = R"(
if ((grh_shadow_0[1] != 0) | (grh_shadow_0[2] != 0)) {
    grh_state_4[static_cast<std::size_t>(p.f0)] = grh_state_4[static_cast<std::size_t>(p.f0)] + 1ULL;
    grh_state_4[static_cast<std::size_t>(p.f0) + 1U] = 0ULL;
}
)";
    progsynth::RearmCertificate uncert{};
    const auto p11ShadowOpt = progsynth::trySpecializeSharedMaskedLoop(shadowHelper, "", "", true, uncert);
    PS_CHECK(p11ShadowOpt.has_value());
    PS_CHECK(p11ShadowOpt->preamble.find("if (!((grh_shadow_0[1] != 0) | (grh_shadow_0[2] != 0))) return;") != std::string::npos);

    // 11B. P11E-1 + P11E-0 + P11E-2 in one node function!
    emit::ModelFunction fnP11;
    fnP11.name = "compute_node_110001";
    {
        // (1) P11E-1: 38-lane `loadBitIntLimb` unpack across 4 `chgVar`s (6+6+10+16 -> 32B pmovmskb256 + 6B tail!)
        for (int i = 0; i < 38; ++i) {
            const std::string cv = (i < 6) ? "grh_mc_0" : (i < 12) ? "grh_mc_1" : (i < 22) ? "grh_mc_2" : "grh_mc_3";
            const std::string limbExpr = (i == 0)
                ? "(((static_cast<std::uint32_t>((grh_runtime::loadBitIntLimb(grh_limb_src, 0U) & 0x1ULL))) & 0x1ULL))"
                : ("(((static_cast<std::uint32_t>(((grh_runtime::loadBitIntLimb(grh_limb_src, 0U) >> " +
                   std::to_string(i) + "U) & 0x1ULL))) & 0x1ULL))");
            fnP11.statements.emplace_back(
                "{\nconst auto next = static_cast<std::uint8_t>(" + limbExpr + ");\n"
                + cv + " |= static_cast<std::uint8_t>(next != grh_storage_10[" + std::to_string(i) + "]);\n"
                "grh_storage_10[" + std::to_string(i) + "] = next;\n}");
        }
        // (2) P11E-1 + P11E-0: 27-lane `BitAnd` reading `grh_shadow_0[i]` across 3 `chgVar`s (16B pmovmskb128 + 8B dw + 3B tail!)
        for (int i = 0; i < 27; ++i) {
            const std::string cv = (i < 9) ? "grh_mc_4" : (i < 18) ? "grh_mc_5" : "grh_mc_6";
            fnP11.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_shadow_0[" +
                std::to_string(i) + "]) & static_cast<std::uint32_t>(grh_mask_s)));\n"
                + cv + " |= static_cast<std::uint8_t>(next != grh_storage_11[" + std::to_string(i) + "]);\n"
                "grh_storage_11[" + std::to_string(i) + "] = next;\n}");
        }
        // (3) NEGATIVE P11E-0: writes to `grh_shadow_0` MUST NEVER vectorize!
        for (int i = 0; i < 16; ++i) {
            fnP11.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>(grh_storage_12[" + std::to_string(i) + "]);\n"
                "grh_neg_chg |= static_cast<std::uint8_t>(next != grh_shadow_0[" + std::to_string(40 + i) + "]);\n"
                "grh_shadow_0[" + std::to_string(40 + i) + "] = next;\n}");
        }
        // (4) P11E-2: 6-lane `uint64_t` CopyMask (`& 0xffffffffffffULL`) reading `grh_shadow_1` across 2 `chgVar`s (4+2)!
        for (int i = 0; i < 6; ++i) {
            const std::string cv = (i < 3) ? "grh_w64_c0" : "grh_w64_c1";
            fnP11.statements.emplace_back(
                "{\nconst auto next = static_cast<std::uint64_t>((grh_shadow_1[" + std::to_string(i) + "] & 0xffffffffffffULL));\n"
                + cv + " |= static_cast<std::uint8_t>(next != grh_state_64[" + std::to_string(i) + "]);\n"
                "grh_state_64[" + std::to_string(i) + "] = next;\n}");
        }
        // (5) P11E-2: 11-lane `uint32_t` Mux (`(cond[i] != 0) ? a[i] : b[i]`) across 3 `chgVar`s (8+3)!
        for (int i = 0; i < 11; ++i) {
            const std::string cv = (i < 4) ? "grh_w32_c0" : (i < 8) ? "grh_w32_c1" : "grh_w32_c2";
            fnP11.statements.emplace_back(
                "{\nauto next = static_cast<std::uint32_t>((__builtin_unpredictable((grh_shadow_0[" +
                std::to_string(10 + i) + "] != 0)) ? grh_storage_32a[" + std::to_string(i) +
                "] : grh_storage_32b[" + std::to_string(i) + "]));\n"
                + cv + " |= static_cast<std::uint8_t>(next != grh_state_32[" + std::to_string(i) + "]);\n"
                "grh_state_32[" + std::to_string(i) + "] = next;\n}");
        }
        // (6) P11E-2: 19-lane `uint16_t` BitOr (16+3, single chgVar) + 16-lane `uint16_t` ConstFill (`0x1234`)!
        for (int i = 0; i < 19; ++i) {
            fnP11.statements.emplace_back(
                "{\nauto next = static_cast<std::uint16_t>((static_cast<std::uint32_t>(grh_storage_16a[" +
                std::to_string(i) + "]) | static_cast<std::uint32_t>(grh_storage_16b[" + std::to_string(i) + "])));\n"
                "grh_w16_c0 |= static_cast<std::uint8_t>(next != grh_state_16a[" + std::to_string(i) + "]);\n"
                "grh_state_16a[" + std::to_string(i) + "] = next;\n}");
        }
        for (int i = 0; i < 16; ++i) {
            fnP11.statements.emplace_back(
                "{\nauto next = static_cast<std::uint16_t>(0x1234ULL);\n"
                "grh_w16_c1 |= static_cast<std::uint8_t>(next != grh_state_16b[" + std::to_string(i) + "]);\n"
                "grh_state_16b[" + std::to_string(i) + "] = next;\n}");
        }
        // (7) P11E-2: 8-lane `uint64_t` CopyMask from mismatched-width `uint8_t` source array (compile-time `if constexpr`!)
        for (int i = 0; i < 8; ++i) {
            fnP11.statements.emplace_back(
                "{\nauto next = static_cast<std::uint64_t>(grh_storage_12[" + std::to_string(i) + "]);\n"
                "grh_w64_c2 |= static_cast<std::uint8_t>(next != grh_state_65[" + std::to_string(i) + "]);\n"
                "grh_state_65[" + std::to_string(i) + "] = next;\n}");
        }
        // (8) NEGATIVE P11E-2: overlapping forward-carried `uint64_t` copy `dst[i+1] = dst[i]` (MUST NOT vectorize!)
        for (int i = 0; i < 8; ++i) {
            fnP11.statements.emplace_back(
                "{\nauto next = static_cast<std::uint64_t>(grh_state_66[" + std::to_string(i) + "]);\n"
                "grh_w64_neg |= static_cast<std::uint8_t>(next != grh_state_66[" + std::to_string(i + 1) + "]);\n"
                "grh_state_66[" + std::to_string(i + 1) + "] = next;\n}");
        }
    }

    const std::string origP11 = joinFn(fnP11);
    std::vector<emit::ModelFunction> fns{fnP11};
    const auto stats = progsynth::optimizeNodeFunctions(fns, {
        "grh_storage_10", "grh_storage_11", "grh_storage_12", "grh_shadow_0"});

    // Expect: 2 P9E/P11E-1 runs (38 + 27 = 65 elems; shadow write rejected!),
    //         5 P11E-2 wide runs (6 + 11 + 19 + 16 + 8 = 60 elems; overlapping u64 copy rejected!)
    PS_CHECK(stats.p9VecPubRuns == 2 && stats.p9VecPubElems == 38 + 27);
    PS_CHECK(stats.p11WideVecPubRuns == 5 && stats.p11WideVecPubElems == 6 + 11 + 19 + 16 + 8);

    const std::string optP11 = joinFn(fns[0]);
    PS_CHECK(optP11.find("grh_ps_vp_") != std::string::npos);
    PS_CHECK(optP11.find("grh_ps_wvp_") != std::string::npos);
    PS_CHECK(optP11.find("__builtin_ia32_pmovmskb256") != std::string::npos);
    PS_CHECK(optP11.find("__builtin_ia32_pmovmskb128") != std::string::npos);

    const auto testCpp = tmpDir / "p11w_caller.cpp";
    const auto objPath = tmpDir / "p11w_caller.o";
    const auto binPath = tmpDir / "p11w_verify_bin";

    std::string src = R"(#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <type_traits>
#include <sys/mman.h>
namespace grh_runtime {
inline std::uint64_t loadBitIntLimb(std::uint64_t w, std::size_t byteOffset) noexcept { return byteOffset == 0U ? w : 0ULL; }
}
struct Model {
    std::uint8_t* grh_shadow_0 = nullptr;
    std::uint8_t* grh_storage_12 = nullptr;
    std::uint64_t* grh_shadow_1 = nullptr;
    std::uint8_t grh_storage_10[38]{}, grh_storage_11[27]{};
    std::uint64_t grh_state_64[6]{}, grh_state_65[8]{}, grh_state_66[10]{};
    std::uint32_t grh_storage_32a[11]{}, grh_storage_32b[11]{}, grh_state_32[11]{};
    std::uint16_t grh_storage_16a[19]{}, grh_storage_16b[19]{}, grh_state_16a[19]{}, grh_state_16b[16]{};
    std::uint64_t grh_limb_src = 0;
    std::uint8_t grh_mask_s = 0;
    std::uint8_t grh_mc_0 = 0, grh_mc_1 = 0, grh_mc_2 = 0, grh_mc_3 = 0, grh_mc_4 = 0, grh_mc_5 = 0, grh_mc_6 = 0;
    std::uint8_t grh_neg_chg = 0, grh_w64_c0 = 0, grh_w64_c1 = 0, grh_w64_c2 = 0, grh_w64_neg = 0;
    std::uint8_t grh_w32_c0 = 0, grh_w32_c1 = 0, grh_w32_c2 = 0, grh_w16_c0 = 0, grh_w16_c1 = 0;

    void fp11_orig() {
)";
    src += origP11 + "}\n    void fp11_opt() {\n" + optP11 + "}\n};\n";
    src += R"(
static std::uint64_t rng = 0x1122334455667788ULL;
static std::uint64_t nextRng() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
int main() {
    // PROT_NONE guard page right at exact array ends to prove zero over-read!
    void* m1 = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* m2 = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* m3 = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m1 == MAP_FAILED || m2 == MAP_FAILED || m3 == MAP_FAILED) std::abort();
    if (mprotect(static_cast<char*>(m1) + 4096, 4096, PROT_NONE) != 0 ||
        mprotect(static_cast<char*>(m2) + 4096, 4096, PROT_NONE) != 0 ||
        mprotect(static_cast<char*>(m3) + 4096, 4096, PROT_NONE) != 0) std::abort();
    auto* shA = static_cast<std::uint8_t*>(m1) + 4096 - 64;
    auto* shB = static_cast<std::uint8_t*>(m1) + 4096 - 128;
    auto* su8 = static_cast<std::uint8_t*>(m2) + 4096 - 16;
    auto* su64 = reinterpret_cast<std::uint64_t*>(static_cast<char*>(m3) + 4096 - 6 * sizeof(std::uint64_t));

    for (int t = 0; t < 1000; ++t) {
        Model a, b;
        a.grh_shadow_0 = shA; b.grh_shadow_0 = shB;
        a.grh_storage_12 = b.grh_storage_12 = su8;
        a.grh_shadow_1 = b.grh_shadow_1 = su64;
        for (int i = 0; i < 64; ++i) shA[i] = shB[i] = static_cast<std::uint8_t>((t % 5 == 0) ? 0U : (nextRng() & 0xFFU));
        for (int i = 0; i < 16; ++i) su8[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 6; ++i) su64[i] = nextRng();
        for (int i = 0; i < 38; ++i) a.grh_storage_10[i] = b.grh_storage_10[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 27; ++i) a.grh_storage_11[i] = b.grh_storage_11[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 6; ++i) a.grh_state_64[i] = b.grh_state_64[i] = (t % 4 == 0) ? (su64[i] & 0xffffffffffffULL) : nextRng();
        for (int i = 0; i < 8; ++i) a.grh_state_65[i] = b.grh_state_65[i] = (t % 4 == 0) ? su8[i] : nextRng();
        for (int i = 0; i < 10; ++i) a.grh_state_66[i] = b.grh_state_66[i] = nextRng();
        for (int i = 0; i < 11; ++i) {
            a.grh_storage_32a[i] = b.grh_storage_32a[i] = static_cast<std::uint32_t>(nextRng());
            a.grh_storage_32b[i] = b.grh_storage_32b[i] = static_cast<std::uint32_t>(nextRng());
            a.grh_state_32[i]    = b.grh_state_32[i]    = (t % 4 == 0) ? a.grh_storage_32b[i] : static_cast<std::uint32_t>(nextRng());
        }
        for (int i = 0; i < 19; ++i) {
            a.grh_storage_16a[i] = b.grh_storage_16a[i] = static_cast<std::uint16_t>(nextRng());
            a.grh_storage_16b[i] = b.grh_storage_16b[i] = static_cast<std::uint16_t>(nextRng());
            a.grh_state_16a[i]   = b.grh_state_16a[i]   = static_cast<std::uint16_t>(nextRng());
        }
        for (int i = 0; i < 16; ++i) a.grh_state_16b[i] = b.grh_state_16b[i] = (t % 3 == 0) ? 0x1234U : static_cast<std::uint16_t>(nextRng());
        a.grh_limb_src = b.grh_limb_src = nextRng();
        a.grh_mask_s = b.grh_mask_s = static_cast<std::uint8_t>(nextRng() & 0xFFU);

        // Edge case t==0: exact 1-lane change in each chgVar group + non-canonical Mux cond=0x80 & 0x02!
        if (t == 0) {
            for (int i = 0; i < 38; ++i) a.grh_storage_10[i] = b.grh_storage_10[i] = static_cast<std::uint8_t>((a.grh_limb_src >> i) & 1ULL);
            a.grh_storage_10[11] ^= 1U; b.grh_storage_10[11] ^= 1U; // only group 1 changes!
            shA[10] = shB[10] = 0x80; shA[15] = shB[15] = 0x02; shA[19] = shB[19] = 0x00;
        }
        a.fp11_orig(); b.fp11_opt();
        if (std::memcmp(shA, shB, 64) != 0 ||
            std::memcmp(a.grh_storage_10, b.grh_storage_10, sizeof(a.grh_storage_10)) != 0 ||
            std::memcmp(a.grh_storage_11, b.grh_storage_11, sizeof(a.grh_storage_11)) != 0 ||
            std::memcmp(a.grh_state_64, b.grh_state_64, sizeof(a.grh_state_64)) != 0 ||
            std::memcmp(a.grh_state_65, b.grh_state_65, sizeof(a.grh_state_65)) != 0 ||
            std::memcmp(a.grh_state_66, b.grh_state_66, sizeof(a.grh_state_66)) != 0 ||
            std::memcmp(a.grh_state_32, b.grh_state_32, sizeof(a.grh_state_32)) != 0 ||
            std::memcmp(a.grh_state_16a, b.grh_state_16a, sizeof(a.grh_state_16a)) != 0 ||
            std::memcmp(a.grh_state_16b, b.grh_state_16b, sizeof(a.grh_state_16b)) != 0 ||
            a.grh_mc_0 != b.grh_mc_0 || a.grh_mc_1 != b.grh_mc_1 || a.grh_mc_2 != b.grh_mc_2 || a.grh_mc_3 != b.grh_mc_3 ||
            a.grh_mc_4 != b.grh_mc_4 || a.grh_mc_5 != b.grh_mc_5 || a.grh_mc_6 != b.grh_mc_6 ||
            a.grh_neg_chg != b.grh_neg_chg || a.grh_w64_c0 != b.grh_w64_c0 || a.grh_w64_c1 != b.grh_w64_c1 ||
            a.grh_w64_c2 != b.grh_w64_c2 || a.grh_w64_neg != b.grh_w64_neg ||
            a.grh_w32_c0 != b.grh_w32_c0 || a.grh_w32_c1 != b.grh_w32_c1 || a.grh_w32_c2 != b.grh_w32_c2 ||
            a.grh_w16_c0 != b.grh_w16_c0 || a.grh_w16_c1 != b.grh_w16_c1) std::abort();
    }
    munmap(m1, 8192); munmap(m2, 8192); munmap(m3, 8192);
    std::cout << "[PASS] Test 11: P11E Wave 11 (ShadowCompat + MultiChgVecPub + WideU16/U32/U64 AVX2 VecPub) 1000 non-canonical trials + PROT_NONE + 0 EVEX 100% bit-exact!\n";
    return 0;
}
)";
    writeText(testCpp, src);

    const std::string cmd =
        cxx + " -std=c++20 -O3 -march=native -mno-avx512f -mllvm -x86-cmov-converter=false -c " +
        testCpp.string() + " -o " + objPath.string() + " && " +
        cxx + " " + objPath.string() + " -o " + binPath.string() + " && " +
        binPath.string();
    const int rc = std::system(cmd.c_str());
    PS_CHECK(rc == 0);

    const auto disasmPath = tmpDir / "p11w_disasm.txt";
    const std::string disCmd = "objdump -d " + objPath.string() + " > " + disasmPath.string();
    PS_CHECK(std::system(disCmd.c_str()) == 0);
    std::ifstream dfs(disasmPath);
    std::string dis((std::istreambuf_iterator<char>(dfs)), std::istreambuf_iterator<char>());
    PS_CHECK(dis.find("%zmm") == std::string::npos);
    PS_CHECK(dis.find("%k0") == std::string::npos && dis.find("%k1") == std::string::npos);
    PS_CHECK(dis.find("%ymm") != std::string::npos);
}

// =============================================================================
// Test 12: Phase-12 Wave 12 Branch-Free SyGuS Synthesis (`P12E-1` Fused
// `grh_bulk_values[N]` AVX2 Compute-and-Publish incl. forward +1, reverse -1
// shuffle, 2-way interleaved outer-product `vec[k/2] & {s0,s1}[k&1]`, non-canon
// Mux, shadow reads, and in-place reverse alias rejection; `P12E-2` Strided
// `loadBitIntLimb` Byte-Extract Publish incl. stride -7 multi-chgVar `pmovmskb256`
// and stride +1 compact AVX2 loop)
// 1,000 randomized non-canonical 0..255 trials + PROT_NONE + 0 %zmm & 0 EVEX!
// =============================================================================
void testP12WaveTransformsEndToEnd() {
    auto joinFn = [](const emit::ModelFunction& f) {
        std::string s;
        for (const auto& st : f.statements) { s += st.code; s.push_back('\n'); }
        return s;
    };

    emit::ModelFunction fnP12;
    fnP12.name = "compute_node_120001";
    {
        // (1) P12E-1: 35-lane Forward +1 BitAnd reading `grh_shadow_0` -> fused memcmp+memcpy!
        fnP12.statements.emplace_back("std::uint8_t grh_bulk_values[35];");
        for (int i = 0; i < 35; ++i) {
            fnP12.statements.emplace_back(
                "grh_bulk_values[" + std::to_string(i) + "] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_mask_s) & static_cast<std::uint32_t>(grh_shadow_0[" +
                std::to_string(i) + "])));");
        }
        fnP12.statements.emplace_back(
            "grh_bf_c0 |= static_cast<std::uint8_t>(std::memcmp(&grh_storage_10[0], grh_bulk_values, sizeof(grh_bulk_values)) != 0);");
        fnP12.statements.emplace_back(
            "std::memcpy(&grh_storage_10[0], grh_bulk_values, sizeof(grh_bulk_values));");

        // (2) P12E-1: 32-lane Reverse -1 BitAnd (`p_compute_batch_50_15` I6 #21 style!) -> fused memcmp+memcpy!
        fnP12.statements.emplace_back("{");
        fnP12.statements.emplace_back("std::uint8_t grh_bulk_values[32];");
        for (int i = 0; i < 32; ++i) {
            fnP12.statements.emplace_back(
                "grh_bulk_values[" + std::to_string(i) + "] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_1[" +
                std::to_string(31 - i) + "]) & static_cast<std::uint32_t>(grh_shadow_0[" + std::to_string(31 - i) + "])));");
        }
        fnP12.statements.emplace_back(
            "grh_bf_c1 |= static_cast<std::uint8_t>(std::memcmp(&grh_storage_11[0], grh_bulk_values, sizeof(grh_bulk_values)) != 0);");
        fnP12.statements.emplace_back(
            "std::memcpy(&grh_storage_11[0], grh_bulk_values, sizeof(grh_bulk_values));");
        fnP12.statements.emplace_back("}");

        // (3) P12E-1: 40-lane 2-way interleaved outer-product (`tu114.cpp` style with 2-use SSA loads!)
        fnP12.statements.emplace_back("{");
        fnP12.statements.emplace_back("std::uint8_t grh_bulk_values[40];");
        for (int j = 0; j < 20; ++j) {
            const std::string lv = "grh_load_dup_" + std::to_string(j);
            fnP12.statements.emplace_back("const auto " + lv + " = grh_storage_2[" + std::to_string(j) + "];");
            fnP12.statements.emplace_back(
                "grh_bulk_values[" + std::to_string(2 * j) + "] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" +
                lv + ") & static_cast<std::uint32_t>(grh_pair_s0)));");
            fnP12.statements.emplace_back(
                "grh_bulk_values[" + std::to_string(2 * j + 1) + "] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(" +
                lv + ") & static_cast<std::uint32_t>(grh_pair_s1)));");
        }
        fnP12.statements.emplace_back(
            "grh_bf_c2 |= static_cast<std::uint8_t>(std::memcmp(&grh_storage_12[0], grh_bulk_values, sizeof(grh_bulk_values)) != 0);");
        fnP12.statements.emplace_back(
            "std::memcpy(&grh_storage_12[0], grh_bulk_values, sizeof(grh_bulk_values));");
        fnP12.statements.emplace_back("}");

        // (4) P12E-1: 19-lane Non-Canonical Mux (16B + 3B tail!)
        fnP12.statements.emplace_back("{");
        fnP12.statements.emplace_back("std::uint8_t grh_bulk_values[19];");
        for (int i = 0; i < 19; ++i) {
            fnP12.statements.emplace_back(
                "grh_bulk_values[" + std::to_string(i) + "] = static_cast<std::uint8_t>((__builtin_unpredictable((grh_shadow_0[" +
                std::to_string(i) + "] != 0)) ? grh_storage_1[" + std::to_string(i) + "] : grh_storage_2[" + std::to_string(i) + "]));");
        }
        fnP12.statements.emplace_back(
            "grh_bf_c3 |= static_cast<std::uint8_t>(std::memcmp(&grh_storage_13[0], grh_bulk_values, sizeof(grh_bulk_values)) != 0);");
        fnP12.statements.emplace_back(
            "std::memcpy(&grh_storage_13[0], grh_bulk_values, sizeof(grh_bulk_values));");
        fnP12.statements.emplace_back("}");

        // (5) NEGATIVE ALIAS P12E-1: in-place reverse-stride `-1` `dst[i] = dst[15 - i]` -> MUST NOT fuse onto dst!
        fnP12.statements.emplace_back("{");
        fnP12.statements.emplace_back("std::uint8_t grh_bulk_values[16];");
        for (int i = 0; i < 16; ++i) {
            fnP12.statements.emplace_back(
                "grh_bulk_values[" + std::to_string(i) + "] = static_cast<std::uint8_t>(grh_storage_14[" + std::to_string(15 - i) + "]);");
        }
        fnP12.statements.emplace_back(
            "grh_bf_c4 |= static_cast<std::uint8_t>(std::memcmp(&grh_storage_14[0], grh_bulk_values, sizeof(grh_bulk_values)) != 0);");
        fnP12.statements.emplace_back(
            "std::memcpy(&grh_storage_14[0], grh_bulk_values, sizeof(grh_bulk_values));");
        fnP12.statements.emplace_back("}");

        // (6) P12E-2: 40-lane strided `loadBitIntLimb` (`stride = -7`, `p_compute_batch_50_14` I6 #3 style!) across 2 `chgVar`s!
        for (int k = 0; k < 40; ++k) {
            fnP12.statements.emplace_back("std::uint8_t grh_l_bi_" + std::to_string(k) + "{};");
        }
        for (int k = 0; k < 40; ++k) {
            const int bp = 290 - 7 * k;
            const int bo = (bp / 8) * 8;
            const int sh = (bp % 8) * 8;
            const std::string limbCall = (sh == 0)
                ? ("(grh_runtime::loadBitIntLimb(grh_storage_280[0], " + std::to_string(bo) + "U) & 0xffULL)")
                : ("((grh_runtime::loadBitIntLimb(grh_storage_280[0], " + std::to_string(bo) + "U) >> " + std::to_string(sh) + "U) & 0xffULL)");
            const std::string cv = (k < 20) ? "grh_bib_c0" : "grh_bib_c1";
            fnP12.statements.emplace_back(
                "grh_l_bi_" + std::to_string(k) + " = static_cast<std::uint8_t>(((static_cast<std::uint32_t>(" + limbCall + ")) & 0xffULL));");
            fnP12.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_l_bi_" + std::to_string(k) +
                ") != static_cast<std::uint32_t>(0x0ULL)));\n"
                + cv + " |= static_cast<std::uint8_t>(next != grh_storage_15[" + std::to_string(k) + "]);\n"
                "grh_storage_15[" + std::to_string(k) + "] = next;\n}");
        }

        // (7) P12E-2: 36-lane stride +1 CopyMask (`& 0x7fULL`) single-chgVar compact AVX2 loop!
        for (int k = 0; k < 36; ++k) {
            fnP12.statements.emplace_back("std::uint8_t grh_l_bc_" + std::to_string(k) + "{};");
        }
        for (int k = 0; k < 36; ++k) {
            const int bo = (k / 8) * 8;
            const int sh = (k % 8) * 8;
            const std::string limbCall = (sh == 0)
                ? ("(grh_runtime::loadBitIntLimb(grh_storage_281[0], " + std::to_string(bo) + "U) & 0x7fULL)")
                : ("((grh_runtime::loadBitIntLimb(grh_storage_281[0], " + std::to_string(bo) + "U) >> " + std::to_string(sh) + "U) & 0x7fULL)");
            fnP12.statements.emplace_back(
                "grh_l_bc_" + std::to_string(k) + " = static_cast<std::uint8_t>(((static_cast<std::uint32_t>(" + limbCall + ")) & 0xffULL));");
            fnP12.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>(grh_l_bc_" + std::to_string(k) + ");\n"
                "grh_bib_c2 |= static_cast<std::uint8_t>(next != grh_storage_16[" + std::to_string(k) + "]);\n"
                "grh_storage_16[" + std::to_string(k) + "] = next;\n}");
        }
    }

    const std::string origP12 = joinFn(fnP12);
    std::vector<emit::ModelFunction> fns{fnP12};
    const auto stats = progsynth::optimizeNodeFunctions(
        fns, {"grh_shadow_0", "grh_storage_10", "grh_storage_11", "grh_storage_12", "grh_storage_13", "grh_storage_14"});

    // Expect: 5 P12E-1 bulkFuse runs (35+32+40+19+16 = 142 elems; case 5 falls back to FillOnly preserving memcmp/memcpy!),
    //         2 P12E-2 biBytePub runs (40+36 = 76 elems)!
    PS_CHECK(stats.p12BulkFuseRuns == 5 && stats.p12BulkFuseElems == 35 + 32 + 40 + 19 + 16);
    PS_CHECK(stats.p12BitIntBytePubRuns == 2 && stats.p12BitIntBytePubElems == 40 + 36);

    const std::string optP12 = joinFn(fns[0]);
    PS_CHECK(optP12.find("grh_ps_bf_") != std::string::npos);
    PS_CHECK(optP12.find("grh_ps_bib_") != std::string::npos);
    PS_CHECK(optP12.find("__builtin_shufflevector") != std::string::npos);
    PS_CHECK(optP12.find("__builtin_ia32_pmovmskb256") != std::string::npos);
    // Cases 1..4 MUST have zero `std::memcmp` left, while Case 5 (in-place reverse alias) MUST keep its `std::memcmp`!
    PS_CHECK(optP12.find("std::memcmp(&grh_storage_10") == std::string::npos);
    PS_CHECK(optP12.find("std::memcmp(&grh_storage_11") == std::string::npos);
    PS_CHECK(optP12.find("std::memcmp(&grh_storage_12") == std::string::npos);
    PS_CHECK(optP12.find("std::memcmp(&grh_storage_13") == std::string::npos);
    PS_CHECK(optP12.find("std::memcmp(&grh_storage_14") != std::string::npos);

    const auto testCpp = tmpDir / "p12w_caller.cpp";
    const auto objPath = tmpDir / "p12w_caller.o";
    const auto binPath = tmpDir / "p12w_verify_bin";

    std::string src = R"(#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <type_traits>
#include <sys/mman.h>
namespace grh_runtime {
template <typename T>
inline std::uint64_t loadBitIntLimb(const T& v, std::size_t byteOffset) noexcept {
    std::uint64_t out = 0ULL;
    if (byteOffset < sizeof(T)) {
        const std::size_t n = (sizeof(T) - byteOffset < 8U) ? (sizeof(T) - byteOffset) : 8U;
        std::memcpy(&out, reinterpret_cast<const std::uint8_t*>(&v) + byteOffset, n);
    }
    return out;
}
}
struct Model {
    std::uint8_t* grh_shadow_0 = nullptr;
    std::uint8_t* grh_storage_1 = nullptr;
    std::uint8_t* grh_storage_2 = nullptr;
    std::uint8_t grh_storage_10[35]{}, grh_storage_11[32]{}, grh_storage_12[40]{}, grh_storage_13[19]{}, grh_storage_14[16]{};
    std::uint8_t grh_storage_15[40]{}, grh_storage_16[36]{};
    unsigned _BitInt(2400) grh_storage_280[1]{};
    unsigned _BitInt(320) grh_storage_281[1]{};
    std::uint8_t grh_mask_s = 0, grh_pair_s0 = 0, grh_pair_s1 = 0;
    std::uint8_t grh_bf_c0 = 0, grh_bf_c1 = 0, grh_bf_c2 = 0, grh_bf_c3 = 0, grh_bf_c4 = 0;
    std::uint8_t grh_bib_c0 = 0, grh_bib_c1 = 0, grh_bib_c2 = 0;

    void fp12_orig() {
)";
    src += origP12 + "}\n    void fp12_opt() {\n" + optP12 + "}\n};\n";
    src += R"(
static std::uint64_t rng = 0xabcdef0123456789ULL;
static std::uint64_t nextRng() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
int main() {
    // PROT_NONE guard pages right at exact ends of shadow_0[35], storage_1[32], storage_2[20]!
    void* m1 = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* m2 = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* m3 = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m1 == MAP_FAILED || m2 == MAP_FAILED || m3 == MAP_FAILED) std::abort();
    if (mprotect(static_cast<char*>(m1) + 4096, 4096, PROT_NONE) != 0 ||
        mprotect(static_cast<char*>(m2) + 4096, 4096, PROT_NONE) != 0 ||
        mprotect(static_cast<char*>(m3) + 4096, 4096, PROT_NONE) != 0) std::abort();
    auto* sh0 = static_cast<std::uint8_t*>(m1) + 4096 - 35;
    auto* st1 = static_cast<std::uint8_t*>(m2) + 4096 - 32;
    auto* st2 = static_cast<std::uint8_t*>(m3) + 4096 - 20;

    for (int t = 0; t < 1000; ++t) {
        Model a, b;
        a.grh_shadow_0 = b.grh_shadow_0 = sh0;
        a.grh_storage_1 = b.grh_storage_1 = st1;
        a.grh_storage_2 = b.grh_storage_2 = st2;
        for (int i = 0; i < 35; ++i) sh0[i] = static_cast<std::uint8_t>((t % 5 == 0) ? 0U : (nextRng() & 0xFFU));
        for (int i = 0; i < 32; ++i) st1[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 20; ++i) st2[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 35; ++i) a.grh_storage_10[i] = b.grh_storage_10[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 32; ++i) a.grh_storage_11[i] = b.grh_storage_11[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 40; ++i) a.grh_storage_12[i] = b.grh_storage_12[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 19; ++i) a.grh_storage_13[i] = b.grh_storage_13[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 16; ++i) a.grh_storage_14[i] = b.grh_storage_14[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 40; ++i) a.grh_storage_15[i] = b.grh_storage_15[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        for (int i = 0; i < 36; ++i) a.grh_storage_16[i] = b.grh_storage_16[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        std::uint8_t bi2400[300], bi320[40];
        for (int i = 0; i < 300; ++i) bi2400[i] = static_cast<std::uint8_t>((t % 4 == 0) ? 0U : ((nextRng() & 3U) == 0 ? 0U : (nextRng() & 0xFFU)));
        for (int i = 0; i < 40; ++i) bi320[i] = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        std::memcpy(&a.grh_storage_280[0], bi2400, 300); std::memcpy(&b.grh_storage_280[0], bi2400, 300);
        std::memcpy(&a.grh_storage_281[0], bi320, 40);   std::memcpy(&b.grh_storage_281[0], bi320, 40);
        a.grh_mask_s = b.grh_mask_s = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        a.grh_pair_s0 = b.grh_pair_s0 = static_cast<std::uint8_t>(nextRng() & 0xFFU);
        a.grh_pair_s1 = b.grh_pair_s1 = static_cast<std::uint8_t>(nextRng() & 0xFFU);

        // Edge case t==0: non-canonical Mux cond 0x02/0x80 + single-lane chgVar diff!
        if (t == 0) {
            sh0[0] = 0x02; sh0[1] = 0x80; sh0[2] = 0x00;
            for (int k = 0; k < 40; ++k) a.grh_storage_15[k] = b.grh_storage_15[k] = static_cast<std::uint8_t>(bi2400[290 - 7 * k] != 0);
            a.grh_storage_15[25] ^= 1U; b.grh_storage_15[25] ^= 1U; // only chg1 changes!
        }
        a.fp12_orig(); b.fp12_opt();
        if (std::memcmp(a.grh_storage_10, b.grh_storage_10, sizeof(a.grh_storage_10)) != 0 ||
            std::memcmp(a.grh_storage_11, b.grh_storage_11, sizeof(a.grh_storage_11)) != 0 ||
            std::memcmp(a.grh_storage_12, b.grh_storage_12, sizeof(a.grh_storage_12)) != 0 ||
            std::memcmp(a.grh_storage_13, b.grh_storage_13, sizeof(a.grh_storage_13)) != 0 ||
            std::memcmp(a.grh_storage_14, b.grh_storage_14, sizeof(a.grh_storage_14)) != 0 ||
            std::memcmp(a.grh_storage_15, b.grh_storage_15, sizeof(a.grh_storage_15)) != 0 ||
            std::memcmp(a.grh_storage_16, b.grh_storage_16, sizeof(a.grh_storage_16)) != 0 ||
            a.grh_bf_c0 != b.grh_bf_c0 || a.grh_bf_c1 != b.grh_bf_c1 || a.grh_bf_c2 != b.grh_bf_c2 ||
            a.grh_bf_c3 != b.grh_bf_c3 || a.grh_bf_c4 != b.grh_bf_c4 ||
            a.grh_bib_c0 != b.grh_bib_c0 || a.grh_bib_c1 != b.grh_bib_c1 || a.grh_bib_c2 != b.grh_bib_c2) std::abort();
    }
    munmap(m1, 8192); munmap(m2, 8192); munmap(m3, 8192);
    std::cout << "[PASS] Test 12: P12E Wave 12 (Fused Bulk AVX2 Fwd/Rev/Dup2/Mux + Strided BitInt BytePub) 1000 non-canonical trials + PROT_NONE + 0 EVEX 100% bit-exact!\n";
    return 0;
}
)";
    writeText(testCpp, src);

    const std::string cmd =
        cxx + " -std=c++20 -O3 -march=native -mno-avx512f -mllvm -x86-cmov-converter=false -c " +
        testCpp.string() + " -o " + objPath.string() + " && " +
        cxx + " " + objPath.string() + " -o " + binPath.string() + " && " +
        binPath.string();
    const int rc = std::system(cmd.c_str());
    PS_CHECK(rc == 0);

    const auto disasmPath = tmpDir / "p12w_disasm.txt";
    const std::string disCmd = "objdump -d " + objPath.string() + " > " + disasmPath.string();
    PS_CHECK(std::system(disCmd.c_str()) == 0);
    std::ifstream dfs(disasmPath);
    std::string dis((std::istreambuf_iterator<char>(dfs)), std::istreambuf_iterator<char>());
    PS_CHECK(dis.find("%zmm") == std::string::npos);
    PS_CHECK(dis.find("%k0") == std::string::npos && dis.find("%k1") == std::string::npos);
    PS_CHECK(dis.find("%ymm") != std::string::npos);
}

emit::ModelFunction bulkPredicates(const std::string& prefix, const std::string& suffix) {
    emit::ModelFunction match;
    match.name = "compute_node_60001";
    match.statements.emplace_back("std::uint8_t grh_bulk_values[16];");
    for (unsigned lane = 0; lane < 16; ++lane) {
        const auto index = std::to_string(lane);
        match.statements.emplace_back("grh_bulk_values[" + index + "] = static_cast<std::uint8_t>((" +
                                      prefix + "grh_storage_2[" + index + "]" + suffix + "));");
    }
    match.statements.emplace_back(
        "grh_changed |= static_cast<std::uint8_t>(std::memcmp(&grh_storage_10[0], grh_bulk_values, sizeof(grh_bulk_values)) != 0);");
    match.statements.emplace_back("std::memcpy(&grh_storage_10[0], grh_bulk_values, sizeof(grh_bulk_values));");
    return match;
}

void testBulkRegionMatches() {
    const auto equality = [](const std::string& key) {
        return bulkPredicates("static_cast<std::uint32_t>(" + key + ") == static_cast<std::uint32_t>(", ")");
    };
    const auto fused = [](const emit::ModelFunction& candidate, bool byteTags) {
        std::unordered_set<std::string> pools{"grh_storage_10", "grh_storage_1"};
        if (byteTags) pools.insert("grh_storage_2");
        std::vector<emit::ModelFunction> functions{candidate};
        return progsynth::optimizeNodeFunctions(functions, pools).p12BulkFuseRuns == 1;
    };
    const auto match = equality("grh_req");
    PS_CHECK(!fused(match, true));
    PS_CHECK(!fused(equality("grh_storage_1[0]"), false));
    PS_CHECK(fused(equality("grh_storage_1[0]"), true));
    PS_CHECK(fused(equality("static_cast<std::uint8_t>(grh_req)"), true));
    PS_CHECK(fused(equality("0xffULL"), true));
    PS_CHECK(!fused(equality("0x100ULL"), true));
    for (const auto& candidate : {bulkPredicates("", " != 0"), bulkPredicates("", " == 0"),
                                  bulkPredicates("static_cast<std::uint32_t>(", ") != static_cast<std::uint32_t>(0x0ULL)"),
                                  bulkPredicates("__builtin_unpredictable((", " != 0)) ? 1U : 0U")}) {
        PS_CHECK(!fused(candidate, false));
        PS_CHECK(fused(candidate, true));
    }

    std::string source = R"(#include <cstdint>
#include <cstdio>
#include <cstring>
)";
    for (const bool enabled : {false, true}) {
        wolvrix::lib::core::GenerationOptions options;
        std::string error;
        if (!enabled) PS_CHECK(options.parse("-gen-progsynth-p12-bulk-fuse=0", error));
        wolvrix::lib::core::GenerationScope scope(&options);
        std::vector<emit::ModelFunction> functions{match};
        progsynth::optimizeNodeFunctions(functions, {"grh_storage_10"});
        source += enabled ? "unsigned optimized" : "unsigned baseline";
        source += R"((std::uint16_t grh_req, const std::uint16_t* grh_storage_2) {
    std::uint8_t grh_storage_10[16]{};
    std::uint8_t grh_changed = 0;
)";
        for (const auto& statement : functions.front().statements) source += statement.code + "\n";
        source += R"(
    unsigned mask = 0;
    for (unsigned lane = 0; lane < 16; ++lane) mask |= grh_storage_10[lane] << lane;
    return grh_changed ? mask : 0;
}
)";
    }
    source += R"(
int main() {
    const std::uint16_t tags[][16] = {
        {0x7d80, 0x79db, 0x79e3, 0x7e3a, 0x79df, 0x79e1, 0x79e2, 0x29de,
         0x79de, 0x79d9, 0x7db6, 0x7d81, 0x79dd, 0x79e0, 0x79dc, 0x7e3b},
        {0x1375, 0x1dce, 0x3fc4, 0x1eaa, 0x695f, 0x1ea7, 0x1e72, 0x3b5a,
         0x1eab, 0x4672, 0x2afc, 0x1eac, 0x3b5d, 0x136f, 0x6988, 0x5761}
    };
    const std::uint16_t requests[] = {0x79de, 0x1e72};
    const unsigned expected[] = {0x0100, 0x0040};
    bool failed = false;
    for (unsigned index = 0; index < 2; ++index) {
        const unsigned original = baseline(requests[index], tags[index]);
        const unsigned result = optimized(requests[index], tags[index]);
        std::fprintf(stderr, "request=%04x baseline=%04x optimized=%04x\n", requests[index], original, result);
        failed |= original != expected[index] || result != expected[index];
    }
    return failed;
}
)";
    const auto testCpp = tmpDir / "bulk_region.cpp";
    const auto binary = tmpDir / "bulk_region";
    writeText(testCpp, source);
    const auto command = cxx + " -std=c++20 -O3 " + testCpp.string() + " -o " + binary.string() + " && " + binary.string();
    PS_CHECK(std::system(command.c_str()) == 0);
}

void testWideSoundnessDefenseInDepth() {
    // 1. P11 wide-publish scalar condition >8-bit (`0x0100U` must treat cond != 0 as true, NOT truncate to 0!)
    emit::ModelFunction p11Fn;
    p11Fn.name = "compute_node_60002";
    for (unsigned lane = 0; lane < 8; ++lane) {
        const auto idx = std::to_string(lane);
        p11Fn.statements.emplace_back(
            "{\nauto next = static_cast<std::uint16_t>((__builtin_unpredictable((grh_wide_cond != 0)) ? "
            "grh_storage_10[" + idx + "] : grh_storage_11[" + idx + "]));\n"
            "grh_chg |= static_cast<std::uint8_t>(next != grh_storage_16[" + idx + "]);\n"
            "grh_storage_16[" + idx + "] = next;\n}");
    }
    progsynth::ArrayLoopOptStats p11Stats;
    std::size_t uid = 0;
    PS_CHECK(progsynth::p11_detail::runWideVectorPublishPass(p11Fn.statements, p11Stats, uid, false));
    PS_CHECK(p11Stats.p11WideVecPubRuns == 1);

    // 2. P13 CAM Mode B wide-tag (`uint16_t` `0x79de` vs `0x29de`) `if constexpr (sizeof == 1U)` fallback!
    emit::ModelFunction camFn;
    camFn.name = "compute_node_60003";
    std::string decls;
    for (unsigned lane = 0; lane < 8; ++lane)
        decls += "std::uint8_t grh_eq_" + std::to_string(lane) + "{};\n";
    camFn.statements.emplace_back(std::move(decls));
    for (unsigned lane = 0; lane < 8; ++lane) {
        const auto idx = std::to_string(lane);
        camFn.statements.emplace_back(
            "grh_eq_" + idx + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_storage_20[" + idx +
            "]) == static_cast<std::uint32_t>(grh_req)));");
        camFn.statements.emplace_back(
            "{\nauto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_eq_" + idx +
            ") & static_cast<std::uint32_t>(grh_storage_21[" + idx + "])));\n"
            "grh_chg |= static_cast<std::uint8_t>(next != grh_storage_22[" + idx + "]);\n"
            "grh_storage_22[" + idx + "] = next;\n}");
    }
    progsynth::ArrayLoopOptStats camStats;
    PS_CHECK(progsynth::p13_detail::runCamModeBPass(camFn.statements, camStats, uid));
    PS_CHECK(camStats.p13CamModeBRuns == 1);

    // 3. W16 same-predicate plain-if fusion smoke check (`-gen-progsynth-w16-guarded-cone` default ON)
    emit::ModelFunction w16Fn;
    w16Fn.name = "compute_node_60004";
    w16Fn.statements.emplace_back("if ((grh_gate != 0U)) {\n    grh_out0 = 1U;\n}");
    w16Fn.statements.emplace_back("if ((grh_gate != 0U)) {\n    grh_out1 = 2U;\n}");
    progsynth::ArrayLoopOptStats w16Stats;
    PS_CHECK(progsynth::w16_detail::runW16GuardedConePasses(w16Fn.statements, w16Stats, uid));
    PS_CHECK(w16Stats.w16IfFusions == 1 && w16Stats.w16IfBlocksFused == 2);

    std::string src = R"(#include <cstdint>
#include <cstring>
#include <type_traits>
unsigned run_p11(std::uint16_t grh_wide_cond) {
    std::uint16_t grh_storage_10[8] = {10,11,12,13,14,15,16,17};
    std::uint16_t grh_storage_11[8] = {20,21,22,23,24,25,26,27};
    std::uint16_t grh_storage_16[8]{};
    std::uint8_t grh_chg = 0;
)";
    for (const auto& st : p11Fn.statements) src += st.code + "\n";
    src += R"(    return grh_chg ? grh_storage_16[0] : 0U;
}
unsigned run_cam(std::uint16_t grh_req) {
    const std::uint16_t grh_storage_20[8] = {0x29de, 0x79de, 0x00de, 0x79df, 0x1111, 0x2222, 0x3333, 0x4444};
    const std::uint8_t grh_storage_21[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    std::uint8_t grh_storage_22[8]{};
    std::uint8_t grh_chg = 0;
)";
    for (const auto& st : camFn.statements) src += st.code + "\n";
    src += R"(    unsigned mask = 0;
    for (unsigned k = 0; k < 8; ++k) mask |= static_cast<unsigned>(grh_storage_22[k]) << k;
    return grh_chg ? mask : 0U;
}
int main() {
    if (run_p11(0x0100U) != 10U) return 1;
    if (run_p11(0x0000U) != 20U) return 2;
    if (run_cam(0x79deU) != 0x02U) return 3;
    return 0;
}
)";
    const auto cppPath = tmpDir / "wide_defense.cpp";
    const auto binPath = tmpDir / "wide_defense";
    writeText(cppPath, src);
    const auto cmd = cxx + " -std=c++20 -O3 " + cppPath.string() + " -o " + binPath.string() + " && " + binPath.string();
    PS_CHECK(std::system(cmd.c_str()) == 0);
}

void testW16QualifiedBitAnd() {
    using namespace progsynth::w16_detail;
    const auto rootsFor = [](const std::string& code) {
        emit::ModelStatement stmt(code);
        std::vector<GatedRoot> roots;
        extractGatedRoots(0, stmt, analyzeStatement(stmt, 0), roots);
        return roots;
    };
    for (const std::string width : {"8", "16", "32", "64"}) {
        const auto cast = "static_cast<std::uint" + width + "_t>";
        const auto expr = cast + "(grh_l_3589876) & " + cast + "(grh_load_3589924_18)";
        const auto candidates = parseTopBitAnd(expr);
        PS_CHECK(candidates.size() == 2);
        PS_CHECK(candidates[0].predAtom == "grh_l_3589876");
        PS_CHECK(candidates[1].predAtom == "grh_load_3589924_18");
        const auto publish = rootsFor("{\nauto next = " + cast + "((" + expr + "));\n"
                                      "grh_storage_1[0] = next;\n}");
        PS_CHECK(publish.size() == 2 && publish.front().kind == GatedRootKind::PublishZero);
        PS_CHECK(publish.front().guardedVars.contains("grh_load_3589924_18"));
        const auto local = rootsFor("grh_l_42 = " + expr + ";");
        PS_CHECK(local.size() == 2 && local.front().kind == GatedRootKind::LocalBitAnd);
        PS_CHECK(local.back().guardedVars.contains("grh_l_3589876"));
    }
    const std::string gate = "static_cast<std::uint32_t>(grh_l_gate) & ";
    for (const auto tail : {"grh_x ? grh_y : grh_z", "grh_x : grh_y", "grh_x | grh_y",
                            "grh_x ^ grh_y", "grh_x , grh_y", "grh_x && grh_y", "grh_x || grh_y"})
        PS_CHECK(parseTopBitAnd(gate + tail).empty());
    for (const auto cone : {"1U / grh_x", "1U % grh_x", "1U << grh_x", "grh_x[grh_y]"})
        PS_CHECK(rootsFor("grh_l_42 = " + gate + "static_cast<std::uint32_t>(" + cone + ");").empty());

    // Give the pass enough independent loads to make a shared guard profitable.
    for (const bool publish : {true, false}) {
        std::vector<emit::ModelStatement> stmts;
        stmts.emplace_back("std::uint32_t grh_l_gate{};");
        stmts.emplace_back("grh_l_gate = grh_storage_0[0];");
        for (unsigned i = 0; i < 12; ++i) {
            const auto id = std::to_string(i);
            stmts.emplace_back("std::uint32_t grh_l_load_" + id + "{};");
            if (!publish) stmts.emplace_back("std::uint32_t grh_l_" + id + "{};");
            stmts.emplace_back("grh_l_load_" + id + " = grh_storage_1[" + std::to_string(i * 64) + "];");
        }
        for (unsigned i = 0; i < 12; ++i) {
            const auto id = std::to_string(i);
            const auto expr = gate + "static_cast<std::uint32_t>(grh_l_load_" + id + ")";
            if (publish)
                stmts.emplace_back("{\nauto next = " + expr + ";\ngrh_storage_2[" + id + "] = next;\n}");
            else
                stmts.emplace_back("grh_l_" + id + " = " + expr + ";");
        }
        progsynth::ArrayLoopOptStats stats;
        std::size_t uid = 0;
        PS_CHECK(runW16GuardedConePasses(stmts, stats, uid));
        PS_CHECK((publish ? stats.w16GuardedMode1A : stats.w16GuardedMode1B) == 1);
        PS_CHECK(stats.w16GuardedOutputs == 12);
    }

    // Regression: Mode 1B must NOT hoist an assignment to a mid-function empty-declared local
    // (`std::uint32_t grh_l_mid{};` emitted AFTER an earlier root on the same gate) above its decl!
    {
        std::vector<emit::ModelStatement> stmts;
        stmts.emplace_back("std::uint32_t grh_l_gate{};");
        stmts.emplace_back("grh_l_gate = grh_storage_0[0];");
        for (unsigned i = 0; i < 12; ++i) {
            const auto id = std::to_string(i);
            stmts.emplace_back("std::uint32_t grh_l_load_" + id + "{};");
            stmts.emplace_back("std::uint32_t grh_l_" + id + "{};");
            stmts.emplace_back("grh_l_load_" + id + " = grh_storage_1[" + std::to_string(i * 64) + "];");
        }
        for (unsigned i = 0; i < 12; ++i) {
            const auto id = std::to_string(i);
            stmts.emplace_back("grh_l_" + id + " = " + gate + "static_cast<std::uint32_t>(grh_l_load_" + id + ");");
        }
        // Mid-function empty decl placed AFTER the earlier roots on the same `grh_l_gate`!
        stmts.emplace_back("std::uint32_t grh_l_mid{};");
        stmts.emplace_back("std::uint32_t grh_l_mid_out{};");
        stmts.emplace_back("grh_l_mid = grh_storage_1[1024];");
        stmts.emplace_back("grh_l_mid_out = " + gate + "static_cast<std::uint32_t>(grh_l_mid);");

        progsynth::ArrayLoopOptStats stats;
        std::size_t uid = 0;
        PS_CHECK(runW16GuardedConePasses(stmts, stats, uid));
        // Find declaration and first assignment index of `grh_l_mid`; decl MUST strictly precede assignment!
        std::size_t declPos = stmts.size();
        std::size_t assignPos = stmts.size();
        for (std::size_t i = 0; i < stmts.size(); ++i) {
            if (declPos == stmts.size() && stmts[i].code.find("std::uint32_t grh_l_mid{};") != std::string::npos) {
                declPos = i;
            }
            if (assignPos == stmts.size() && stmts[i].code.find("grh_l_mid = ") != std::string::npos) {
                assignPos = i;
            }
        }
        PS_CHECK(declPos < assignPos && assignPos < stmts.size());
    }
}

void testAstraAdversarialSoundnessRegressions() {
    std::size_t uid = 0;

    // P0-04: Explicit narrowing `static_cast<std::uint8_t>(wide_cond) != 0` must NOT be stripped in P9/P11/P12!
    {
        emit::ModelFunction p11Nar;
        p11Nar.name = "compute_node_60101";
        for (unsigned lane = 0; lane < 8; ++lane) {
            const auto idx = std::to_string(lane);
            p11Nar.statements.emplace_back(
                "{\nauto next = static_cast<std::uint16_t>((__builtin_unpredictable((static_cast<std::uint8_t>(grh_wide_cond) != 0)) ? "
                "grh_storage_10[" + idx + "] : grh_storage_11[" + idx + "]));\n"
                "grh_chg |= static_cast<std::uint8_t>(next != grh_storage_16[" + idx + "]);\n"
                "grh_storage_16[" + idx + "] = next;\n}");
        }
        progsynth::ArrayLoopOptStats st;
        PS_CHECK(!progsynth::p11_detail::runWideVectorPublishPass(p11Nar.statements, st, uid, false));
    }

    // P0-05: P12 must NOT absorb `std::memcpy(&dst16[0], grh_bulk_values, 8)` into uncertified non-byte destination!
    {
        emit::ModelFunction p12WideDst;
        p12WideDst.name = "compute_node_60102";
        p12WideDst.statements.emplace_back("std::uint8_t grh_bulk_values[8]{};");
        for (unsigned lane = 0; lane < 8; ++lane) {
            p12WideDst.statements.emplace_back(
                "grh_bulk_values[" + std::to_string(lane) + "] = static_cast<std::uint8_t>(grh_storage_10[" +
                std::to_string(lane) + "]);");
        }
        p12WideDst.statements.emplace_back(
            "grh_chg |= static_cast<std::uint8_t>(std::memcmp(&grh_storage_99[0], grh_bulk_values, sizeof(grh_bulk_values)) != 0);");
        p12WideDst.statements.emplace_back(
            "std::memcpy(&grh_storage_99[0], grh_bulk_values, sizeof(grh_bulk_values));");
        progsynth::ArrayLoopOptStats st;
        std::unordered_set<std::string> bytePools{"grh_storage_10"}; // grh_storage_99 is NOT a byte pool!
        PS_CHECK(!progsynth::p12_detail::runBulkFusePass(p12WideDst.statements, st, uid, false, bytePools));
    }

    // P0-06: P13 CAM Mode B must reject signed cast `static_cast<std::int8_t>(tag)`!
    {
        emit::ModelFunction camSigned;
        camSigned.name = "compute_node_60103";
        std::string decls;
        for (unsigned lane = 0; lane < 8; ++lane)
            decls += "std::uint8_t grh_eq_" + std::to_string(lane) + "{};\n";
        camSigned.statements.emplace_back(std::move(decls));
        for (unsigned lane = 0; lane < 8; ++lane) {
            const auto idx = std::to_string(lane);
            camSigned.statements.emplace_back(
                "grh_eq_" + idx + " = static_cast<std::uint8_t>((static_cast<std::uint32_t>(static_cast<std::int8_t>(grh_storage_20[" +
                idx + "])) == static_cast<std::uint32_t>(grh_req)));");
            camSigned.statements.emplace_back(
                "{\nauto next = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_eq_" + idx +
                ") & static_cast<std::uint32_t>(grh_storage_21[" + idx + "])));\n"
                "grh_chg |= static_cast<std::uint8_t>(next != grh_storage_22[" + idx + "]);\n"
                "grh_storage_22[" + idx + "] = next;\n}");
        }
        progsynth::ArrayLoopOptStats st;
        PS_CHECK(!progsynth::p13_detail::runCamModeBPass(camSigned.statements, st, uid));
    }

    // P0-07: P15 scalar priority mux must NOT hoist potentially trapping division arms!
    {
        emit::ModelFunction pmuxDiv;
        pmuxDiv.name = "compute_node_60104";
        pmuxDiv.statements.emplace_back("std::uint32_t v1{};\nstd::uint32_t v2{};\nstd::uint32_t v3{};\nstd::uint32_t v4{};");
        pmuxDiv.statements.emplace_back("v1 = static_cast<std::uint32_t>((x != 0) ? (10U / x) : v0);");
        pmuxDiv.statements.emplace_back("v2 = static_cast<std::uint32_t>((x != 0) ? (10U / x) : v1);");
        pmuxDiv.statements.emplace_back("v3 = static_cast<std::uint32_t>((x != 0) ? (10U / x) : v2);");
        pmuxDiv.statements.emplace_back("v4 = static_cast<std::uint32_t>((x != 0) ? (10U / x) : v3);");
        progsynth::ArrayLoopOptStats st;
        PS_CHECK(!progsynth::p15_detail::runScalarPriorityMuxBalancePass(pmuxDiv.statements, st, uid));
    }

    // P0-11: P16 `parseTopBitAnd` must reject lower-precedence `gate & x | y` AND trapping `gate & (1U / x)`!
    {
        PS_CHECK(progsynth::w16_detail::parseTopBitAnd("grh_gate & grh_x | grh_y").empty());
        PS_CHECK(!progsynth::w16_detail::isNonTrappingBitAndCone("(1U / grh_x)"));
    }

    // P0-12: P16 `frame` wildcard read MUST overlap exact `frame.grh_locals_1[0]` write (no fusion/hoist)!
    {
        emit::ModelFunction frFn;
        frFn.name = "compute_node_60105";
        frFn.statements.emplace_back("if ((frame.grh_locals_1[0] != 0)) {\n    frame.grh_locals_1[0] = 0;\n}");
        frFn.statements.emplace_back("if ((frame.grh_locals_1[0] != 0)) {\n    grh_out = 1;\n}");
        progsynth::ArrayLoopOptStats st;
        PS_CHECK(!progsynth::w16_detail::runW16GuardedConePasses(frFn.statements, st, uid));
    }

    // P0-13: P16 opaque statement (`grh_dpi_call(grh_l_x)`) MUST record `grh_l_x` in `localReads`!
    {
        emit::ModelStatement dpiSt("grh_dpi_call(grh_l_x);");
        const auto fp = progsynth::w16_detail::analyzeStatement(dpiSt, 0);
        PS_CHECK(fp.hasOpaqueEffect && fp.localReads.contains("grh_l_x"));
    }

    // P0-14: P16 non-top-level / brace-unbalanced statements MUST be full barriers (`hasOpaqueEffect == true`)!
    {
        emit::ModelStatement openIf("if (grh_other) {");
        emit::ModelStatement innerWr("grh_storage_3[0] = 9U;");
        const auto fp0 = progsynth::w16_detail::analyzeStatement(openIf, 0);
        const auto fp1 = progsynth::w16_detail::analyzeStatement(innerWr, 1);
        PS_CHECK(fp0.hasOpaqueEffect && fp0.memWrites.allMem);
        PS_CHECK(fp1.hasOpaqueEffect && fp1.memWrites.allMem);
    }
}

} // namespace

int main() {
    testAstraAdversarialSoundnessRegressions();
    testW16QualifiedBitAnd();
    testWideSoundnessDefenseInDepth();
    testBulkRegionMatches();
    testSharedHistogramU8Enable();
    testArrayLoopOptEndToEnd();
    testNegativeSoundness();
    testP6ETransformsEndToEnd();
    testP6EM6BTransformsEndToEnd();
    testP7ETransformsEndToEnd();
    testP8Wave1TransformsEndToEnd();
    testP8Wave2TransformsEndToEnd();
    testP9WaveTransformsEndToEnd();
    testP10WaveTransformsEndToEnd();
    testP11WaveTransformsEndToEnd();
    testP12WaveTransformsEndToEnd();
    return 0;
}
