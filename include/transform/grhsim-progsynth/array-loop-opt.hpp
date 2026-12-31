#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_ARRAY_LOOP_OPT_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_ARRAY_LOOP_OPT_HPP

#include "transform/grhsim-emit/skeleton.hpp"

#include <cstddef>
#include <string>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform::progsynth {

struct ArrayLoopOptStats {
    std::size_t functionsTouched = 0;
    std::size_t rowOrRuns = 0;
    std::size_t rowOrRows = 0;
    std::size_t maskedZeroRuns = 0;
    std::size_t maskedZeroElems = 0;
    std::size_t maskedCopyRuns = 0;
    std::size_t maskedCopyElems = 0;
    std::size_t maskedMod8Runs = 0;
    std::size_t maskedMod8Elems = 0;
    std::size_t maskedOrPairRuns = 0;
    std::size_t maskedOrPairElems = 0;
    std::size_t guardedZeroKRuns = 0;
    std::size_t guardedZeroKBlocks = 0;
    std::size_t guardedCopyKRuns = 0;
    std::size_t guardedCopyKBlocks = 0;
    std::size_t pack56Tables = 0;
    std::size_t pack56Entries = 0;
    std::size_t memcpyLoops = 0;
    std::size_t memcpyLoopElems = 0;
    std::size_t arrayCopyRuns = 0;
    std::size_t arrayCopyElems = 0;
    std::size_t sat2Runs = 0;
    std::size_t sat2Elems = 0;
    std::size_t prio3Runs = 0;
    std::size_t prio3Tuples = 0;
    std::size_t bitPackRuns = 0;
    std::size_t bitPackWords = 0;
    std::size_t revCopyRuns = 0;
    std::size_t revCopyElems = 0;
    // Phase-8 Wave 8.1 (`P8E-1a`, `P8E-1b`, `P8E-2`, `P8E-3`)
    std::size_t p8VecNzRuns = 0;
    std::size_t p8VecNzLanes = 0;
    std::size_t p8PredSingle = 0;
    std::size_t p8PredWide = 0;
    std::size_t p8PredTerms = 0;
    std::size_t p8SparseWriteLoops = 0;
    std::size_t p8SparseWriteGroups = 0;
    std::size_t p8GuardHoistGroups = 0;
    std::size_t p8GuardHoistWrites = 0;
    std::size_t p8SharedMaskHoisted = 0;
    // Phase-8 Wave 8.2 (`P82E-1` Dot-OR/Indexed-Select, `P82E-2` Priority-Tree, `P8E-4a` Crossbar)
    std::size_t p82RawDotOrs = 0;
    std::size_t p82OneHotIndexed = 0;
    std::size_t p82ContigDotOrs = 0;
    std::size_t p82DotOrTerms = 0;
    std::size_t p82PrioTrees = 0;
    std::size_t p82PrioLanes = 0;
    std::size_t p82CrossbarLoops = 0;
    std::size_t p82CrossbarGroups = 0;
    // Phase-9 Wave 9 (`P9E-1` Vector Publish, `P9E-3` Guard Skip, `P9E-4a` Wide ZeroFill, `P9E-4b` Counter Bank)
    std::size_t p9VecPubRuns = 0;
    std::size_t p9VecPubElems = 0;
    std::size_t p9GuardSkipRuns = 0;
    std::size_t p9GuardSkipBranches = 0;
    std::size_t p9WideZeroFills = 0;
    std::size_t p9CounterBanks = 0;
    std::size_t p9CounterEntries = 0;
    // Phase-10 Wave 10 (`P10E-3` BitInt 1-bit limb extract, `P10E-4` std::array bypass, `P10E-5` Sat2 bank)
    std::size_t p10BitIntExtracts = 0;
    std::size_t p10ArrayBypasses = 0;
    std::size_t p10Sat2Banks = 0;
    std::size_t p10Sat2Entries = 0;
    // Phase-11 Wave 11 (`P11E-2` Branch-Free Multi-Byte u16/u32/u64 AVX2 Vector Publish)
    std::size_t p11WideVecPubRuns = 0;
    std::size_t p11WideVecPubElems = 0;
    // Phase-12 Wave 12 (`P12E-1` Fused `grh_bulk_values` AVX2 Compute-and-Publish, `P12E-2` Strided BitInt Byte Publish)
    std::size_t p12BulkFuseRuns = 0;
    std::size_t p12BulkFuseElems = 0;
    std::size_t p12BitIntBytePubRuns = 0;
    std::size_t p12BitIntBytePubElems = 0;
    // Phase-13 Wave 13 (`P13E-1` Pack72 Direct-DPI + Pack56 Copy-Elim, `P13E-3a` Decode Multi-Mask Unpack,
    // `P13E-2` Byte-SIMD CAM Mode A/B, `P13E-4a` Frame-Aware Dot-OR + 8B SWAR/SSE)
    std::size_t p13Pack72Tables = 0;
    std::size_t p13Pack72Records = 0;
    std::size_t p13Pack56DirectDpi = 0;
    std::size_t p13DecodeUnpackRuns = 0;
    std::size_t p13DecodeUnpackLanes = 0;
    std::size_t p13CamModeAGroups = 0;
    std::size_t p13CamModeAQueries = 0;
    std::size_t p13CamModeBRuns = 0;
    std::size_t p13CamModeBLanes = 0;
    std::size_t p13FrameDotOrTrees = 0;
    std::size_t p13FrameDotOrTerms = 0;
    // Phase-15 Wave 15B (`P15E-1` PLA/Multi-Slice Word Decode, `P15E-2` Array-Mux Proj / Balanced Prio /
    // Piecewise BitPack / Hoisted Small-Port CAM, `P15E-3` Same-Depth SubBlock & Record Bit-Plane SLP,
    // `P15E-4` Tiled Wide-Byte Masked Copy)
    std::size_t p15PlaDecodeRuns = 0;
    std::size_t p15PlaDecodeLanes = 0;
    std::size_t p15ArrayMuxChains = 0;
    std::size_t p15ArrayMuxArraysElim = 0;
    std::size_t p15ScalarPrioTrees = 0;
    std::size_t p15ScalarPrioStages = 0;
    std::size_t p15PiecewisePackRuns = 0;
    std::size_t p15PiecewisePackWords = 0;
    std::size_t p15GuardedSubBlocks = 0;
    std::size_t p15RecordSlpBatches = 0;
    std::size_t p15RecordSlpInstances = 0;
    std::size_t p15TiledByteCopyRuns = 0;
    std::size_t p15TiledByteCopyElems = 0;
    // Wave 16 Tier 1B-M2 (`-gen-progsynth-w16-guarded-cone`, default ON):
    // Multi-Output & Aggregate Guarded Cone Specialization, High-Fanout Publish Guard,
    // and Same-Predicate `grh_sh_out_` / `if` Block Fusion.
    std::size_t w16GuardedCones = 0;
    std::size_t w16GuardedMode1A = 0;
    std::size_t w16GuardedMode1B = 0;
    std::size_t w16GuardedOutputs = 0;
    std::size_t w16GuardedMffcStmts = 0;
    std::size_t w16FanoutGuards = 0;
    std::size_t w16FanoutOrBytes = 0;
    std::size_t w16ShannonFusions = 0;
    std::size_t w16ShannonBlocksFused = 0;
    std::size_t w16IfFusions = 0;
    std::size_t w16IfBlocksFused = 0;
};

// Optimize unrolled contiguous row-OR and masked/guarded state-array update loops
// in generated compute_node_* / p_compute_batch_* functions using out-of-line
// AVX-512 runtime kernels (0 AVX-512 intrinsics emitted in model TUs).
// Controlled by `-gen-progsynth-array-loop` (default ON; `0` disables).
ArrayLoopOptStats optimizeNodeFunctions(std::vector<emit::ModelFunction>& functions,
                                        const std::unordered_set<std::string>& bytePools = {},
                                        std::size_t threads = 1);

} // namespace wolvrix::lib::transform::progsynth

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_ARRAY_LOOP_OPT_HPP
