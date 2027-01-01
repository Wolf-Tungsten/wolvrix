#include "core/generation_options.hpp"
#include "transform/grhsim-guide/model.hpp"

#include "internal.hpp"

#include "../scalar-logic.hpp"
#include "core/attributes.hpp"
#include "core/detail/serialization_ids.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-partition/events.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::guide {
namespace {

namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

constexpr std::uint32_t maxTrackedBits = 2048;
constexpr std::uint32_t noState = std::numeric_limits<std::uint32_t>::max();

[[noreturn]] void invalidTrace(const std::filesystem::path& path, std::string_view reason)
{
    throw std::runtime_error(path.string() + ": " + std::string(reason));
}

template <typename T>
void readExact(std::istream& in, T* dst, std::size_t count, const std::filesystem::path& path,
               std::string_view what)
{
    if (count == 0)
        return;
    if (!in.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(count * sizeof(T))))
        invalidTrace(path, std::string("truncated ") + std::string(what));
}

std::size_t resolveWorkerCount(std::size_t requested, std::size_t workItems) noexcept
{
    if (workItems <= 1)
        return 1;
    if (requested > 0)
        return std::min(requested, workItems);
    const std::size_t hw = std::thread::hardware_concurrency();
    const std::size_t autoThreads = std::clamp<std::size_t>(hw / 4, 1, 16);
    return std::min(autoThreads, workItems);
}

template <typename Fn>
void parallelFor(std::size_t numThreads, std::size_t count, Fn&& fn)
{
    if (count == 0)
        return;
    const std::size_t w = std::min(std::max<std::size_t>(1, numThreads), count);
    if (w == 1) {
        for (std::size_t i = 0; i < count; ++i)
            fn(0, i);
        return;
    }
    std::atomic<std::size_t> next{0};
    std::mutex errMu;
    std::exception_ptr firstErr;
    std::vector<std::thread> workers;
    workers.reserve(w);
    for (std::size_t tid = 0; tid < w; ++tid) {
        workers.emplace_back([&, tid, options = core::GenerationScope::current()]() {
            const core::GenerationScope scope(options);
            try {
                while (true) {
                    const std::size_t idx = next.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= count)
                        break;
                    fn(tid, idx);
                }
            } catch (...) {
                std::lock_guard<std::mutex> lock(errMu);
                if (!firstErr)
                    firstErr = std::current_exception();
                next.store(count, std::memory_order_relaxed);
            }
        });
    }
    for (auto& t : workers)
        t.join();
    if (firstErr)
        std::rethrow_exception(firstErr);
}

struct LeafData {
    std::uint32_t stateIdx = 0;
    std::uint32_t leafIdx = 0;
    std::vector<std::uint8_t> bytes;
};

struct PhaseRec {
    std::uint64_t evalIdx = 0;
    std::array<std::uint64_t, 8> pi{};
    std::array<std::uint64_t, 10> dpi{};
    std::vector<std::pair<std::uint32_t, std::uint64_t>> v2Inputs;
    std::vector<LeafData> deltas;
};

struct BlockRec {
    std::uint64_t startEval = 0;
    std::uint32_t length = 0;
    std::uint8_t isVal = 0;
    std::vector<LeafData> initNz;
    std::vector<PhaseRec> phases;
};

struct SrcTrace {
    std::uint32_t formatVersion = 1; // 1 = GrhSrc01, 2 = GrhSrc02
    std::uint32_t nFields = 0;
    std::uint32_t nInputs = 0;
    std::uint32_t margPhases = 0;
    std::vector<std::string> inputNames;
    std::vector<std::uint32_t> inputWidth;
    std::vector<std::uint32_t> inputToValOrd;
    std::vector<std::string> fieldNames;
    std::vector<std::uint32_t> fieldWidth;
    std::vector<std::uint32_t> fieldLeafCnt;
    std::vector<std::uint32_t> fieldLeafBytes;
    std::vector<std::uint32_t> fieldIsArr;
    std::vector<std::uint32_t> margToggle;
    std::vector<std::uint32_t> margNz;
    std::vector<BlockRec> blocks;

    // Mapping between trace field index and dense local state index [0..nStates).
    std::vector<std::uint32_t> fieldToState;
    std::vector<std::uint8_t> fieldToBit; // 0xff for normal states; 0..63 for bit-plane lanes
    std::vector<std::uint32_t> stateToField;
    std::size_t matchedStates = 0;
    std::size_t matchedInputs = 0;

    // Precomputed scalar state bit-plane layout for this trace.
    std::vector<std::uint32_t> scPlaneOff;
    std::vector<std::uint32_t> scWidth;
    std::size_t scTotalPlanes = 0;
};

constexpr std::uint32_t kMaxTraceFields = 10'000'000u;
constexpr std::uint32_t kMaxTraceInputs = 1'000'000u;
constexpr std::uint32_t kMaxTraceBlocks = 65'536u;
constexpr std::uint32_t kMaxTraceNameBytes = 65'536u;
constexpr std::uint32_t kMaxTraceRecordBytes = 16u << 20;

SrcTrace loadSrcTrace(const std::filesystem::path& path,
                      const std::unordered_map<std::string, std::uint32_t>& stateSymToIdx,
                      const std::unordered_map<std::string, std::pair<std::uint32_t, std::uint8_t>>& bitplaneSymToStateBit,
                      const std::vector<std::uint8_t>& stateBitplaneWidth,
                      const std::unordered_map<std::string, std::uint32_t>& piNameToValOrd,
                      std::size_t numStates)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        invalidTrace(path, "cannot open GrhSrc01/GrhSrc02 trace file");
    std::array<char, 8> magic{};
    readExact(in, magic.data(), magic.size(), path, "magic header");
    const std::string_view magicSv(magic.data(), magic.size());
    SrcTrace tr;
    if (magicSv == "GrhSrc01") {
        tr.formatVersion = 1;
    } else if (magicSv == "GrhSrc02") {
        tr.formatVersion = 2;
    } else {
        invalidTrace(path, "invalid GrhSrc magic (expected GrhSrc01 or GrhSrc02)");
    }

    std::array<std::uint32_t, 6> hdr{};
    readExact(in, hdr.data(), hdr.size(), path, "header");
    tr.nFields = hdr[0];
    tr.nInputs = (tr.formatVersion == 2) ? hdr[1] : 0u;
    const std::uint32_t nBlocks = hdr[2];
    tr.margPhases = hdr[4];
    if (tr.nFields > kMaxTraceFields)
        invalidTrace(path, "GrhSrc field count exceeds safety limit");
    if (tr.nInputs > kMaxTraceInputs)
        invalidTrace(path, "GrhSrc input count exceeds safety limit");
    if (nBlocks > kMaxTraceBlocks)
        invalidTrace(path, "GrhSrc block count exceeds safety limit");

    if (tr.formatVersion == 2) {
        tr.inputNames.resize(tr.nInputs);
        tr.inputWidth.resize(tr.nInputs);
        tr.inputToValOrd.assign(tr.nInputs, 0u);
        for (std::uint32_t i = 0; i < tr.nInputs; ++i) {
            std::array<std::uint32_t, 2> imeta{};
            readExact(in, imeta.data(), imeta.size(), path, "input metadata");
            if (imeta[0] > kMaxTraceNameBytes)
                invalidTrace(path, "GrhSrc02 input name length exceeds safety limit");
            tr.inputNames[i].resize(imeta[0]);
            if (imeta[0] > 0)
                readExact(in, tr.inputNames[i].data(), imeta[0], path, "input name");
            tr.inputWidth[i] = imeta[1];
            if (const auto it = piNameToValOrd.find(tr.inputNames[i]); it != piNameToValOrd.end()) {
                tr.inputToValOrd[i] = it->second;
                ++tr.matchedInputs;
            }
        }
    }

    tr.fieldNames.resize(tr.nFields);
    tr.fieldWidth.resize(tr.nFields);
    tr.fieldLeafCnt.resize(tr.nFields);
    tr.fieldLeafBytes.resize(tr.nFields);
    tr.fieldIsArr.resize(tr.nFields);
    tr.fieldToState.assign(tr.nFields, noState);
    tr.fieldToBit.assign(tr.nFields, 0xff);
    tr.stateToField.assign(numStates, noState);

    for (std::uint32_t i = 0; i < tr.nFields; ++i) {
        std::array<std::uint32_t, 5> meta{};
        readExact(in, meta.data(), meta.size(), path, "field metadata");
        if (meta[0] > kMaxTraceNameBytes)
            invalidTrace(path, "GrhSrc field name length exceeds safety limit");
        tr.fieldNames[i].resize(meta[0]);
        if (meta[0] > 0)
            readExact(in, tr.fieldNames[i].data(), meta[0], path, "field name");
        tr.fieldWidth[i] = meta[1];
        tr.fieldLeafCnt[i] = meta[2];
        tr.fieldLeafBytes[i] = meta[3];
        tr.fieldIsArr[i] = meta[4];

        if (const auto it = stateSymToIdx.find(tr.fieldNames[i]); it != stateSymToIdx.end()) {
            tr.fieldToState[i] = it->second;
            tr.stateToField[it->second] = i;
            ++tr.matchedStates;
        } else if (!bitplaneSymToStateBit.empty()) {
            if (const auto bpIt = bitplaneSymToStateBit.find(tr.fieldNames[i]); bpIt != bitplaneSymToStateBit.end()) {
                tr.fieldToState[i] = bpIt->second.first;
                tr.fieldToBit[i] = bpIt->second.second;
                ++tr.matchedStates;
            }
        }
    }

    tr.margToggle.resize(tr.nFields);
    tr.margNz.resize(tr.nFields);
    readExact(in, tr.margToggle.data(), tr.nFields, path, "marginal toggle counters");
    readExact(in, tr.margNz.data(), tr.nFields, path, "marginal nonzero counters");

    tr.blocks.resize(nBlocks);
    for (std::uint32_t bi = 0; bi < nBlocks; ++bi) {
        std::array<std::uint64_t, 3> bhdr{};
        readExact(in, bhdr.data(), bhdr.size(), path, "block header");
        auto& blk = tr.blocks[bi];
        blk.startEval = bhdr[0];
        blk.length = static_cast<std::uint32_t>(bhdr[1]);
        blk.isVal = static_cast<std::uint8_t>(bhdr[2]);
        if (blk.length == 0 || blk.length > 64)
            invalidTrace(path, "invalid GrhSrc block length (expected 1..64)");

        std::uint32_t nzCnt = 0;
        readExact(in, &nzCnt, 1, path, "block init count");
        if (nzCnt > kMaxTraceFields)
            invalidTrace(path, "GrhSrc block init count exceeds safety limit");
        blk.initNz.resize(nzCnt);
        for (std::uint32_t j = 0; j < nzCnt; ++j) {
            std::array<std::uint32_t, 3> rh{};
            readExact(in, rh.data(), rh.size(), path, "init record header");
            if (rh[2] > kMaxTraceRecordBytes)
                invalidTrace(path, "GrhSrc init record byte length exceeds safety limit");
            blk.initNz[j].stateIdx = rh[0];
            blk.initNz[j].leafIdx = rh[1];
            blk.initNz[j].bytes.resize(rh[2]);
            readExact(in, blk.initNz[j].bytes.data(), rh[2], path, "init record bytes");
        }

        blk.phases.resize(blk.length);
        for (std::uint32_t t = 0; t < blk.length; ++t) {
            auto& pr = blk.phases[t];
            readExact(in, &pr.evalIdx, 1, path, "phase eval index");
            if (tr.formatVersion == 1) {
                readExact(in, pr.pi.data(), pr.pi.size(), path, "phase PI values");
                readExact(in, pr.dpi.data(), pr.dpi.size(), path, "phase DPI values");
            } else {
                std::uint32_t piCnt = 0;
                readExact(in, &piCnt, 1, path, "phase input count");
                if (piCnt > kMaxTraceInputs)
                    invalidTrace(path, "GrhSrc02 phase input count exceeds safety limit");
                pr.v2Inputs.resize(piCnt);
                for (std::uint32_t j = 0; j < piCnt; ++j) {
                    std::uint32_t inputIdx = 0;
                    std::uint64_t val = 0;
                    readExact(in, &inputIdx, 1, path, "phase input index");
                    readExact(in, &val, 1, path, "phase input value");
                    pr.v2Inputs[j] = {inputIdx, val};
                }
            }
            std::uint32_t dCnt = 0;
            readExact(in, &dCnt, 1, path, "phase delta count");
            if (dCnt > kMaxTraceFields)
                invalidTrace(path, "GrhSrc phase delta count exceeds safety limit");
            pr.deltas.resize(dCnt);
            for (std::uint32_t j = 0; j < dCnt; ++j) {
                std::array<std::uint32_t, 3> dh{};
                readExact(in, dh.data(), dh.size(), path, "delta record header");
                if (dh[2] > kMaxTraceRecordBytes)
                    invalidTrace(path, "GrhSrc delta record byte length exceeds safety limit");
                pr.deltas[j].stateIdx = dh[0];
                pr.deltas[j].leafIdx = dh[1];
                pr.deltas[j].bytes.resize(dh[2]);
                readExact(in, pr.deltas[j].bytes.data(), dh[2], path, "delta record bytes");
            }
        }
    }

    tr.scPlaneOff.assign(numStates, noState);
    tr.scWidth.assign(numStates, 0);
    tr.scTotalPlanes = 0;
    for (std::size_t s = 0; s < numStates; ++s) {
        if (s < stateBitplaneWidth.size() && stateBitplaneWidth[s] > 0) {
            tr.scPlaneOff[s] = static_cast<std::uint32_t>(tr.scTotalPlanes);
            tr.scWidth[s] = std::min<std::uint32_t>(stateBitplaneWidth[s], maxTrackedBits);
            tr.scTotalPlanes += tr.scWidth[s];
            continue;
        }
        const std::uint32_t fi = tr.stateToField[s];
        if (fi == noState || tr.fieldIsArr[fi])
            continue;
        tr.scPlaneOff[s] = static_cast<std::uint32_t>(tr.scTotalPlanes);
        tr.scWidth[s] = std::min<std::uint32_t>(tr.fieldWidth[fi], maxTrackedBits);
        tr.scTotalPlanes += tr.scWidth[s];
    }
    return tr;
}

struct LaneArray {
    std::uint32_t len = 0;
    std::uint32_t leafW = 0;
    std::array<std::vector<std::uint64_t>, 64> elems;
};

inline std::uint64_t extractLaneU64(const Word* planes, std::uint32_t w, int lane) noexcept
{
    const std::uint32_t lim = std::min<std::uint32_t>(w, 64);
    std::uint64_t out = 0;
    for (std::uint32_t b = 0; b < lim; ++b)
        out |= ((planes[b] >> lane) & 1ULL) << b;
    return out;
}

inline void scatterLaneU64(Word* planes, std::uint32_t w, int lane, std::uint64_t val) noexcept
{
    const std::uint32_t lim = std::min<std::uint32_t>(w, 64);
    const Word mask = Word{1} << lane;
    for (std::uint32_t b = 0; b < lim; ++b) {
        if ((val >> b) & 1ULL)
            planes[b] |= mask;
        else
            planes[b] &= ~mask;
    }
}

inline Word phaseMaskForLength(std::uint32_t len) noexcept
{
    return (len >= 64) ? allActiveWord : ((Word{1} << len) - 1);
}

inline Word transitionMaskForLength(std::uint32_t len) noexcept
{
    if (len <= 1)
        return 0;
    return phaseMaskForLength(len) & ~Word{1};
}

// Flat pre-resolved structures so evalBlock64 NEVER touches core::Graph in the hot loop.
struct FlatCombUpdate {
    std::uint32_t enableOrd = 0;
    std::uint32_t dataOrd = 0;
    std::uint32_t idxOff = 0;
    std::uint16_t idxCnt = 0;
};

struct FlatEvalOp {
    core::OperationKind kind{};
    std::uint32_t oOrd = 0;
    std::uint32_t ov = 0;
    std::uint32_t inOff = 0;
    std::uint32_t aux = 0;      // sliceStart / edgeSense / stateIdx / combBaseOrd
    std::uint32_t extraOff = 0; // combUpdateOff or constOff
    std::uint16_t inCnt = 0;
    std::uint16_t extraCnt = 0; // combUpdateCnt or constBytes
};

struct FlatNeedOp {
    std::uint32_t oOrd = 0;
    std::uint32_t inOff = 0;
    std::uint32_t stateIdx = noState;
    std::uint16_t inCnt = 0;
    std::uint8_t isEventOp = 0;
    std::uint8_t isReadOp = 0;
};

struct PrecomputedGraph {
    std::uint32_t nVals = 0;
    std::uint32_t nOps = 0;
    std::uint32_t nStates = 0;

    std::vector<std::uint32_t> valWidth;
    std::vector<std::uint32_t> valTrackW;
    std::vector<std::uint32_t> valPlaneOff;
    std::vector<std::uint32_t> valArrayLen;
    std::vector<std::uint32_t> valLeafWidth;
    std::vector<std::uint32_t> valShapeOff;
    std::vector<std::uint16_t> valShapeCnt;
    std::vector<std::uint8_t> valIsSigned;
    std::vector<std::int8_t> valPiIdx;
    std::vector<std::int8_t> valDpiIdx;
    std::vector<std::uint8_t> valIsClock;
    std::vector<std::uint8_t> valIsConst;
    std::vector<std::uint32_t> piVals;
    std::vector<std::uint32_t> dpiVals;

    std::vector<std::uint32_t> stateDeclOpOrd;
    std::unordered_map<std::string, std::uint32_t> stateSymToIdx;
    std::unordered_map<std::string, std::pair<std::uint32_t, std::uint8_t>> bitplaneSymToStateBit;
    std::unordered_map<std::string, std::uint32_t> piNameToValOrd;
    std::vector<std::uint8_t> stateBitplaneWidth;
    std::unordered_map<std::uint32_t, std::uint32_t> declOpOrdToState;
    std::vector<std::vector<std::uint32_t>> stateArrayShape;

    std::vector<std::uint32_t> flatShapes;
    std::vector<std::uint32_t> flatIns;
    std::vector<std::uint8_t> constPool;
    std::vector<FlatCombUpdate> flatCombUpdates;
    std::vector<std::uint32_t> flatCombIndices;
    std::vector<FlatEvalOp> evalOps;
    std::vector<FlatNeedOp> needOps;
    std::vector<std::uint32_t> opPrimaryResult;
    std::size_t totalPlanes = 0;
};

PrecomputedGraph prepareGraph(const core::Graph& graph, const SerializedIndex& valIndex,
                              const SerializedIndex& opIndex)
{
    PrecomputedGraph pg;
    pg.nVals = static_cast<std::uint32_t>(graph.values().size());
    pg.nOps = static_cast<std::uint32_t>(graph.operations().size());

    pg.valWidth.assign(pg.nVals + 1, 0);
    pg.valTrackW.assign(pg.nVals + 1, 0);
    pg.valPlaneOff.assign(pg.nVals + 1, 0);
    pg.valArrayLen.assign(pg.nVals + 1, 0);
    pg.valLeafWidth.assign(pg.nVals + 1, 0);
    pg.valShapeOff.assign(pg.nVals + 1, 0);
    pg.valShapeCnt.assign(pg.nVals + 1, 0);
    pg.valIsSigned.assign(pg.nVals + 1, 0);
    pg.valPiIdx.assign(pg.nVals + 1, -1);
    pg.valDpiIdx.assign(pg.nVals + 1, -1);
    pg.valIsClock.assign(pg.nVals + 1, 0);
    pg.valIsConst.assign(pg.nVals + 1, 0);

    // Reserve [0 .. maxTrackedBits) as an always-zero guard plane so ordinal 0 or
    // non-scalar values can never alias val 1 (clock).
    pg.totalPlanes = maxTrackedBits;

    core::detail::forEachSerializedValue(graph, [&](std::uint32_t ord, core::ValueId v) {
        const auto lt = graph.valueLogicalType(v);
        pg.valWidth[ord] = static_cast<std::uint32_t>(std::max<std::int32_t>(0, lt.width));
        pg.valTrackW[ord] = std::min<std::uint32_t>(pg.valWidth[ord], maxTrackedBits);
        pg.valIsSigned[ord] = lt.isSigned ? 1 : 0;
        if (!lt.shape.empty()) {
            std::uint32_t elems = 1;
            pg.valShapeOff[ord] = static_cast<std::uint32_t>(pg.flatShapes.size());
            pg.valShapeCnt[ord] = static_cast<std::uint16_t>(lt.shape.size());
            for (const auto d : lt.shape) {
                const auto dim = static_cast<std::uint32_t>(std::max<std::int64_t>(1, d));
                pg.flatShapes.push_back(dim);
                elems *= dim;
            }
            pg.valArrayLen[ord] = elems;
            pg.valLeafWidth[ord] = static_cast<std::uint32_t>(std::max<std::int32_t>(0, lt.leafWidth()));
        } else if (pg.valTrackW[ord] > 0) {
            pg.valPlaneOff[ord] = static_cast<std::uint32_t>(pg.totalPlanes);
            pg.totalPlanes += pg.valTrackW[ord];
        }
        if (const auto def = graph.valueDef(v); def && graph.opKind(def) == grh::op::constant)
            pg.valIsConst[ord] = 1;
    });

    // Map primary inputs by symbol name (for GrhSrc02) and positionally for the first 8 (GrhSrc01).
    const auto inputs = graph.inputPorts();
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto vOrd = valIndex.find(graph.id(), inputs[i].value);
        if (!vOrd)
            continue;
        pg.piNameToValOrd.emplace(inputs[i].name, vOrd);
        const auto disp = graph.valueDisplayName(inputs[i].value);
        if (!disp.empty() && disp != inputs[i].name)
            pg.piNameToValOrd.emplace(disp, vOrd);
        if (i < 8) {
            pg.valPiIdx[vOrd] = static_cast<std::int8_t>(i);
            pg.piVals.push_back(vOrd);
        }
        std::string lower = inputs[i].name;
        for (char& ch : lower) {
            if (ch >= 'A' && ch <= 'Z')
                ch = static_cast<char>(ch + ('a' - 'A'));
        }
        if (lower == "clock" || lower == "clk" || lower.ends_with("_clock") || lower.ends_with("_clk"))
            pg.valIsClock[vOrd] = 1;
    }

    std::vector<std::uint32_t> opToState(pg.nOps + 1, noState);
    pg.opPrimaryResult.assign(pg.nOps + 1, 0);

    std::vector<core::ValueId> xsRamDpi, xsFlashDpi, xsJtagDpi, genericDpi;
    core::detail::forEachSerializedOperation(graph, [&](std::uint32_t ord, core::OperationId op) {
        const auto kind = graph.opKind(op);
        const auto results = graph.opResults(op);
        if (!results.empty())
            pg.opPrimaryResult[ord] = valIndex.find(graph.id(), results.front());

        if (kind == grh::op::registerDecl || kind == grh::op::latch) {
            const std::uint32_t sIdx = static_cast<std::uint32_t>(pg.stateDeclOpOrd.size());
            pg.stateDeclOpOrd.push_back(ord);
            pg.declOpOrdToState.emplace(ord, sIdx);
            const auto bpNames = core::readAttribute<std::vector<std::string>>(graph, op, "grhsim.bitplane.names");
            if (bpNames && !bpNames->empty() && bpNames->size() <= 64) {
                pg.stateBitplaneWidth.push_back(static_cast<std::uint8_t>(bpNames->size()));
                for (std::size_t b = 0; b < bpNames->size(); ++b)
                    pg.bitplaneSymToStateBit.emplace((*bpNames)[b], std::make_pair(sIdx, static_cast<std::uint8_t>(b)));
            } else {
                pg.stateBitplaneWidth.push_back(0);
                pg.stateSymToIdx.emplace(graph.operationDisplayName(op), sIdx);
            }
            opToState[ord] = sIdx;
            const auto st = grh::stateLogicalType(graph, op);
            std::vector<std::uint32_t> dims;
            for (const auto d : st.shape)
                dims.push_back(static_cast<std::uint32_t>(std::max<std::int64_t>(1, d)));
            pg.stateArrayShape.push_back(std::move(dims));
        } else if (kind == sim::op::dpicCall && !results.empty()) {
            std::string_view target;
            if (const auto attr = graph.opAttrRange(op).find("targetImportSymbol"))
                target = attr->value().asString();
            if (target == "difftest_ram_read") {
                for (const auto r : results) xsRamDpi.push_back(r);
            } else if (target == "flash_read") {
                for (const auto r : results) xsFlashDpi.push_back(r);
            } else if (target == "jtag_tick") {
                for (const auto r : results) xsJtagDpi.push_back(r);
            }
            for (const auto r : results)
                genericDpi.push_back(r);
        }
    });

    pg.nStates = static_cast<std::uint32_t>(pg.stateDeclOpOrd.size());

    // Bind DPI outputs (XiangShan targetImportSymbol convention when present, else positional).
    if (!xsRamDpi.empty() || !xsFlashDpi.empty() || !xsJtagDpi.empty()) {
        for (std::size_t i = 0; i < xsRamDpi.size() && i < 4; ++i) {
            const auto vo = valIndex.find(graph.id(), xsRamDpi[i]);
            if (vo) { pg.valDpiIdx[vo] = static_cast<std::int8_t>(i); pg.dpiVals.push_back(vo); }
        }
        if (!xsFlashDpi.empty()) {
            const auto vo = valIndex.find(graph.id(), xsFlashDpi.front());
            if (vo) { pg.valDpiIdx[vo] = 4; pg.dpiVals.push_back(vo); }
        }
        for (std::size_t i = 0; i < xsJtagDpi.size() && i < 5; ++i) {
            const auto vo = valIndex.find(graph.id(), xsJtagDpi[i]);
            if (vo) { pg.valDpiIdx[vo] = static_cast<std::int8_t>(5 + i); pg.dpiVals.push_back(vo); }
        }
    } else {
        for (std::size_t i = 0; i < genericDpi.size() && i < 10; ++i) {
            const auto vo = valIndex.find(graph.id(), genericDpi[i]);
            if (vo) { pg.valDpiIdx[vo] = static_cast<std::int8_t>(i); pg.dpiVals.push_back(vo); }
        }
    }

    // Build flat need-op table & shared flat operand ordinals for all operations.
    std::vector<std::uint32_t> opInOff(pg.nOps + 1, 0);
    std::vector<std::uint16_t> opInCnt(pg.nOps + 1, 0);
    pg.flatIns.reserve(static_cast<std::size_t>(pg.nOps) * 2 + 16);
    pg.needOps.reserve(pg.nOps);

    core::detail::forEachSerializedOperation(graph, [&](std::uint32_t ord, core::OperationId op) {
        const auto kind = graph.opKind(op);
        if (kind == grh::op::registerDecl || kind == grh::op::latch || kind == grh::op::dpicImport)
            return;
        const bool isRead = partition::isRead(kind);
        if (isRead || sim::isWriter(kind)) {
            if (const auto decl = partition::stateDeclaration(graph, op)) {
                const auto dOrd = opIndex.find(graph.id(), decl);
                if (const auto it = pg.declOpOrdToState.find(dOrd); it != pg.declOpOrdToState.end())
                    opToState[ord] = it->second;
            }
        }
        const auto operands = graph.opOperands(op);
        const std::uint32_t off = static_cast<std::uint32_t>(pg.flatIns.size());
        const std::uint16_t cnt = static_cast<std::uint16_t>(std::min<std::size_t>(operands.size(), 65535));
        for (std::uint16_t i = 0; i < cnt; ++i)
            pg.flatIns.push_back(valIndex.find(graph.id(), operands[i]));
        opInOff[ord] = off;
        opInCnt[ord] = cnt;

        const bool isEventOp = (kind == sim::op::registerWritePort ||
                                kind == sim::op::registerWriteMaskPort ||
                                kind == sim::op::registerWriteArrayPort ||
                                kind == sim::op::registerWriteArrayMaskPort ||
                                kind == sim::op::systemTask ||
                                kind == sim::op::dpicCall);
        pg.needOps.push_back({
            ord,
            off,
            opToState[ord],
            cnt,
            static_cast<std::uint8_t>(isEventOp ? 1 : 0),
            static_cast<std::uint8_t>(isRead ? 1 : 0),
        });
    });

    // Build flat topological evaluation table (zero Graph lookups during evalBlock64!).
    const auto topoOps = partition::topologicalOperations(graph);
    pg.evalOps.reserve(topoOps.size());
    for (const auto op : topoOps) {
        const std::uint32_t oOrd = opIndex.find(graph.id(), op);
        if (!oOrd)
            continue;
        const std::uint32_t ov = pg.opPrimaryResult[oOrd];
        if (!ov || pg.valDpiIdx[ov] >= 0)
            continue;
        const auto kind = graph.opKind(op);
        FlatEvalOp fop;
        fop.kind = kind;
        fop.oOrd = oOrd;
        fop.ov = ov;
        fop.inOff = opInOff[oOrd];
        fop.inCnt = opInCnt[oOrd];

        if (kind == grh::op::constant) {
            const auto results = graph.opResults(op);
            const auto rv = results.front();
            const std::uint32_t trackW = pg.valTrackW[ov];
            if (trackW > 0) {
                if (const auto lit = detail::logicLiteral(graph, rv, static_cast<std::int32_t>(maxTrackedBits))) {
                    const std::uint32_t nBytes = (trackW + 7) / 8;
                    fop.extraOff = static_cast<std::uint32_t>(pg.constPool.size());
                    fop.extraCnt = static_cast<std::uint16_t>(nBytes);
                    pg.constPool.resize(pg.constPool.size() + nBytes, 0);
                    std::uint8_t* buf = pg.constPool.data() + fop.extraOff;
                    const std::uint32_t nWords = lit->getNumWords();
                    const std::uint64_t* raw = lit->getRawPtr();
                    for (std::uint32_t b = 0; b < trackW; ++b) {
                        const std::uint32_t wi = b / 64;
                        if (wi < nWords && ((raw[wi] >> (b % 64)) & 1ULL))
                            buf[b / 8] |= static_cast<std::uint8_t>(1u << (b % 8));
                    }
                }
            }
        } else if (kind == grh::op::sliceStatic) {
            if (const auto ss = graph.opAttrRange(op).find("sliceStart"))
                fop.aux = static_cast<std::uint32_t>(std::max<std::int64_t>(0, ss->value().asInt()));
        } else if (kind == sim::op::edgeDetect) {
            fop.aux = 3;
            if (const auto edge = graph.opAttrRange(op).find("edge")) {
                const auto s = edge->value().asString();
                fop.aux = (s == "posedge") ? 1 : (s == "negedge") ? 2 : 3;
            }
        } else if (kind == grh::op::registerReadPort || kind == grh::op::latchReadPort ||
                   kind == grh::op::registerReadArrayPort) {
            fop.aux = opToState[oOrd];
        } else if (kind == grh::op::combArrayUpdate) {
            const grh::CombArrayUpdateView view(graph, op);
            fop.aux = valIndex.find(graph.id(), view.base());
            fop.extraOff = static_cast<std::uint32_t>(pg.flatCombUpdates.size());
            std::uint16_t ucnt = 0;
            for (const auto entry : view) {
                FlatCombUpdate fu;
                fu.enableOrd = valIndex.find(graph.id(), entry.enable);
                fu.dataOrd = valIndex.find(graph.id(), entry.data);
                fu.idxOff = static_cast<std::uint32_t>(pg.flatCombIndices.size());
                fu.idxCnt = static_cast<std::uint16_t>(entry.indices.size());
                for (const auto ix : entry.indices)
                    pg.flatCombIndices.push_back(valIndex.find(graph.id(), ix));
                pg.flatCombUpdates.push_back(fu);
                ++ucnt;
            }
            fop.extraCnt = ucnt;
        }
        pg.evalOps.push_back(fop);
    }

    return pg;
}

struct BlockWords {
    Word validTransMask = 0;
    Word risingMask = 0;
    Word fallingMask = 0;
    Word otherMask = 0;
    std::vector<Word> valQ;   // [nVals + 1]
    std::vector<Word> valD;   // [nVals + 1]
    std::vector<Word> opN;    // [nOps + 1]
    std::vector<Word> opF;    // [nOps + 1]
    std::vector<Word> stateD; // [nStates]
};

void evalBlock64(const PrecomputedGraph& pg, const SrcTrace& tr, const BlockRec& blk,
                 std::vector<Word>& planes, BlockWords& out)
{
    const std::uint32_t len = blk.length;
    const Word validMask = phaseMaskForLength(len);
    const Word transMask = transitionMaskForLength(len);

    // 1. Pack pre-eval scalar states and build sparse log for array states.
    std::vector<Word> scPlanesPre(tr.scTotalPlanes, 0);
    std::vector<std::vector<std::uint8_t>> curScalar(pg.nStates);

    struct ArrPhaseLog {
        std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> initMap;
        std::unordered_map<std::uint32_t, std::vector<std::pair<std::uint8_t, std::vector<std::uint8_t>>>> updates;
    };
    std::vector<ArrPhaseLog> arrLogs(pg.nStates);

    auto setBitplaneLane = [&](std::uint32_t s, std::uint8_t bit, bool val) {
        auto& bytes = curScalar[s];
        const std::size_t needBytes = (static_cast<std::size_t>(pg.stateBitplaneWidth[s]) + 7u) / 8u;
        if (bytes.size() < needBytes)
            bytes.resize(needBytes, 0);
        if (val)
            bytes[bit / 8u] |= static_cast<std::uint8_t>(1u << (bit % 8u));
        else
            bytes[bit / 8u] &= static_cast<std::uint8_t>(~(1u << (bit % 8u)));
    };

    for (const auto& lf : blk.initNz) {
        if (lf.stateIdx >= tr.nFields)
            continue;
        const std::uint32_t s = tr.fieldToState[lf.stateIdx];
        if (s == noState)
            continue;
        const std::uint8_t bpBit = tr.fieldToBit[lf.stateIdx];
        if (bpBit != 0xff) {
            if (!lf.bytes.empty() && ((lf.bytes[0] & 1u) != 0))
                setBitplaneLane(s, bpBit, true);
        } else if (!tr.fieldIsArr[lf.stateIdx]) {
            curScalar[s] = lf.bytes;
        } else {
            arrLogs[s].initMap[lf.leafIdx] = lf.bytes;
        }
    }

    // Track only nonzero scalar states so the per-phase sweep is O(active_states) instead of O(139k * 64)!
    std::vector<std::uint32_t> activeScalars;
    std::vector<std::uint8_t> inActiveScalars(pg.nStates, 0);
    for (std::uint32_t s = 0; s < pg.nStates; ++s) {
        if (tr.scPlaneOff[s] != noState && !curScalar[s].empty()) {
            activeScalars.push_back(s);
            inActiveScalars[s] = 1;
        }
    }

    out.stateD.assign(pg.nStates, 0);
    std::array<std::array<Word, 64>, 8> piPlanes{};
    std::array<std::array<Word, 64>, 10> dpiPlanes{};
    std::vector<std::array<Word, 64>> v2PiPlanes;
    if (tr.formatVersion == 2 && tr.nInputs > 0)
        v2PiPlanes.resize(tr.nInputs);
    for (std::uint32_t k = 0; k < len; ++k) {
        const auto& pr = blk.phases[k];
        const Word kBit = Word{1} << k;
        if (tr.formatVersion == 1) {
            for (int p = 0; p < 8; ++p) {
                std::uint64_t v = pr.pi[p];
                while (v) {
                    const int b = std::countr_zero(v);
                    piPlanes[p][b] |= kBit;
                    v &= v - 1;
                }
            }
            for (int d = 0; d < 10; ++d) {
                std::uint64_t v = pr.dpi[d];
                while (v) {
                    const int b = std::countr_zero(v);
                    dpiPlanes[d][b] |= kBit;
                    v &= v - 1;
                }
            }
        } else {
            for (const auto& [inIdx, rawVal] : pr.v2Inputs) {
                if (inIdx >= tr.nInputs || tr.inputToValOrd[inIdx] == 0)
                    continue;
                std::uint64_t v = rawVal;
                auto& dst = v2PiPlanes[inIdx];
                while (v) {
                    const int b = std::countr_zero(v);
                    dst[b] |= kBit;
                    v &= v - 1;
                }
            }
        }
        for (const std::uint32_t s : activeScalars) {
            const auto& bytes = curScalar[s];
            const std::uint32_t off = tr.scPlaneOff[s];
            const std::uint32_t maxB = std::min<std::uint32_t>(tr.scWidth[s], static_cast<std::uint32_t>(bytes.size()) * 8);
            for (std::uint32_t b = 0; b < maxB; ++b) {
                if ((bytes[b / 8] >> (b % 8)) & 1u)
                    scPlanesPre[off + b] |= kBit;
            }
        }
        for (const auto& dl : pr.deltas) {
            if (dl.stateIdx >= tr.nFields)
                continue;
            const std::uint32_t s = tr.fieldToState[dl.stateIdx];
            if (s == noState)
                continue;
            out.stateD[s] |= kBit;
            const std::uint8_t bpBit = tr.fieldToBit[dl.stateIdx];
            if (bpBit != 0xff) {
                setBitplaneLane(s, bpBit, !dl.bytes.empty() && ((dl.bytes[0] & 1u) != 0));
                if (tr.scPlaneOff[s] != noState && !inActiveScalars[s]) {
                    activeScalars.push_back(s);
                    inActiveScalars[s] = 1;
                }
            } else if (!tr.fieldIsArr[dl.stateIdx]) {
                curScalar[s] = dl.bytes;
                if (tr.scPlaneOff[s] != noState && !inActiveScalars[s] && !dl.bytes.empty()) {
                    activeScalars.push_back(s);
                    inActiveScalars[s] = 1;
                }
            } else {
                arrLogs[s].updates[dl.leafIdx].push_back({static_cast<std::uint8_t>(k + 1), dl.bytes});
            }
        }
    }

    auto readArrLeaf = [&](std::uint32_t s, std::uint32_t leafIdx, int k, std::uint8_t* dst, std::uint32_t nBytes) {
        std::memset(dst, 0, nBytes);
        const auto& log = arrLogs[s];
        const std::vector<std::uint8_t>* best = nullptr;
        if (const auto it0 = log.initMap.find(leafIdx); it0 != log.initMap.end())
            best = &it0->second;
        if (const auto itu = log.updates.find(leafIdx); itu != log.updates.end()) {
            for (const auto& [effK, bytes] : itu->second) {
                if (effK <= k)
                    best = &bytes;
                else
                    break;
            }
        }
        if (best)
            std::memcpy(dst, best->data(), std::min<std::size_t>(nBytes, best->size()));
    };

    // 2. Zero planes and seed primary inputs & captured DPI results.
    std::memset(planes.data(), 0, planes.size() * sizeof(Word));
    out.validTransMask = transMask;
    bool foundClock = false;
    Word clkCur = 0;
    if (tr.formatVersion == 1) {
        for (const std::uint32_t v : pg.piVals) {
            if (!foundClock && pg.valIsClock[v]) {
                foundClock = true;
                clkCur = piPlanes[pg.valPiIdx[v]][0] & validMask;
            }
            if (pg.valArrayLen[v] > 0 || pg.valTrackW[v] == 0)
                continue;
            const std::uint32_t w = std::min<std::uint32_t>(pg.valTrackW[v], 64);
            Word* dst = planes.data() + pg.valPlaneOff[v];
            const auto& src = piPlanes[pg.valPiIdx[v]];
            for (std::uint32_t b = 0; b < w; ++b)
                dst[b] = src[b];
        }
        for (const std::uint32_t v : pg.dpiVals) {
            if (pg.valArrayLen[v] > 0 || pg.valTrackW[v] == 0)
                continue;
            const std::uint32_t w = std::min<std::uint32_t>(pg.valTrackW[v], 64);
            Word* dst = planes.data() + pg.valPlaneOff[v];
            const auto& src = dpiPlanes[pg.valDpiIdx[v]];
            for (std::uint32_t b = 0; b < w; ++b)
                dst[b] = src[b];
        }
    } else {
        for (std::uint32_t inIdx = 0; inIdx < tr.nInputs; ++inIdx) {
            const std::uint32_t v = tr.inputToValOrd[inIdx];
            if (v == 0)
                continue;
            if (!foundClock && pg.valIsClock[v]) {
                foundClock = true;
                clkCur = v2PiPlanes[inIdx][0] & validMask;
            }
            if (pg.valArrayLen[v] > 0 || pg.valTrackW[v] == 0)
                continue;
            const std::uint32_t w = std::min<std::uint32_t>(pg.valTrackW[v], 64);
            Word* dst = planes.data() + pg.valPlaneOff[v];
            const auto& src = v2PiPlanes[inIdx];
            for (std::uint32_t b = 0; b < w; ++b)
                dst[b] = src[b];
        }
    }
    if (foundClock) {
        const Word clkPrev = clkCur << 1;
        out.risingMask = (~clkPrev & clkCur) & transMask;
        out.fallingMask = (clkPrev & ~clkCur) & transMask;
        out.otherMask = transMask & ~(out.risingMask | out.fallingMask);
    } else {
        out.risingMask = transMask;
        out.fallingMask = 0;
        out.otherMask = 0;
    }

    std::unordered_map<std::uint32_t, LaneArray> arrVals;
    const auto getP = [&](std::uint32_t vo) noexcept -> const Word* { return planes.data() + pg.valPlaneOff[vo]; };
    const auto getW = [&](std::uint32_t vo) noexcept -> std::uint32_t { return pg.valTrackW[vo]; };
    const auto outP = [&](std::uint32_t vo) noexcept -> Word* { return planes.data() + pg.valPlaneOff[vo]; };
    const std::uint32_t* allIns = pg.flatIns.data();

    // 3. Evaluate all operations in flat topological order (zero Graph API overhead!).
    for (const auto& fop : pg.evalOps) {
        const std::uint32_t ov = fop.ov;
        const std::uint32_t* ins = allIns + fop.inOff;
        const std::uint16_t inCnt = fop.inCnt;

        if (pg.valArrayLen[ov] > 0) {
            if (fop.kind == grh::op::arrayCreate) {
                auto& la = arrVals[ov];
                la.len = pg.valArrayLen[ov];
                la.leafW = pg.valLeafWidth[ov];
                for (std::uint32_t k = 0; k < len; ++k)
                    la.elems[k].assign(la.len, 0);
                for (std::uint32_t ei = 0; ei < inCnt && ei < la.len; ++ei) {
                    const std::uint32_t iv = ins[ei];
                    if (!iv || pg.valArrayLen[iv] > 0)
                        continue;
                    const Word* ip = getP(iv);
                    const std::uint32_t iw = getW(iv);
                    for (std::uint32_t k = 0; k < len; ++k)
                        la.elems[k][ei] = extractLaneU64(ip, iw, static_cast<int>(k));
                }
            } else if (fop.kind == grh::op::assign && inCnt >= 1) {
                const std::uint32_t a = ins[0];
                if (pg.valArrayLen[a] > 0) {
                    if (const auto it = arrVals.find(a); it != arrVals.end())
                        arrVals[ov] = it->second;
                } else if (a > 0) {
                    auto& la = arrVals[ov];
                    la.len = pg.valArrayLen[ov];
                    la.leafW = pg.valLeafWidth[ov];
                    const Word* ap = getP(a);
                    const std::uint32_t aw = getW(a);
                    const std::uint32_t lw = la.leafW;
                    for (std::uint32_t k = 0; k < len; ++k) {
                        la.elems[k].assign(la.len, 0);
                        for (std::uint32_t ei = 0; ei < la.len; ++ei) {
                            const std::uint32_t baseBit = ei * lw;
                            std::uint64_t ev = 0;
                            for (std::uint32_t b = 0; b < lw && baseBit + b < aw && b < 64; ++b)
                                ev |= ((ap[baseBit + b] >> k) & 1ULL) << b;
                            la.elems[k][ei] = ev;
                        }
                    }
                }
            } else if (fop.kind == grh::op::mux && inCnt >= 3) {
                const std::uint32_t s = ins[0];
                const std::uint32_t a = ins[1];
                const std::uint32_t b0 = ins[2];
                const Word* sp = getP(s);
                const std::uint32_t sw = getW(s);
                Word sel = 0;
                for (std::uint32_t b = 0; b < sw; ++b)
                    sel |= sp[b];
                auto& la = arrVals[ov];
                la.len = pg.valArrayLen[ov];
                la.leafW = pg.valLeafWidth[ov];
                const auto itA = arrVals.find(a);
                const auto itB = arrVals.find(b0);
                for (std::uint32_t k = 0; k < len; ++k) {
                    const bool takeA = ((sel >> k) & 1ULL) != 0;
                    if (takeA && itA != arrVals.end())
                        la.elems[k] = itA->second.elems[k];
                    else if (!takeA && itB != arrVals.end())
                        la.elems[k] = itB->second.elems[k];
                    else
                        la.elems[k].assign(la.len, 0);
                }
            } else if (fop.kind == grh::op::registerReadPort || fop.kind == grh::op::latchReadPort ||
                       fop.kind == grh::op::registerReadArrayPort) {
                const std::uint32_t s = fop.aux;
                if (s < pg.nStates) {
                    const std::uint32_t fi = tr.stateToField[s];
                    if (fi != noState) {
                        auto& la = arrVals[ov];
                        la.len = pg.valArrayLen[ov];
                        la.leafW = pg.valLeafWidth[ov];
                        const std::uint32_t lb = tr.fieldLeafBytes[fi];
                        const std::uint32_t lcnt = tr.fieldLeafCnt[fi];
                        const auto& dims = pg.stateArrayShape[s];
                        std::vector<std::uint8_t> buf(lb);
                        const std::uint32_t copyBytes = std::min<std::uint32_t>(lb, 8);
                        for (std::uint32_t k = 0; k < len; ++k) {
                            la.elems[k].assign(la.len, 0);
                            std::uint64_t flatPrefix = 0;
                            bool inRange = true;
                            for (std::uint32_t ax = 0; ax < inCnt; ++ax) {
                                const std::uint32_t ixOrd = ins[ax];
                                const std::uint64_t ix = extractLaneU64(getP(ixOrd), getW(ixOrd), static_cast<int>(k));
                                const std::uint64_t dim = ax < dims.size() ? dims[ax] : lcnt;
                                if (ix >= dim) { inRange = false; break; }
                                flatPrefix = flatPrefix * dim + ix;
                            }
                            if (!inRange)
                                continue;
                            const std::uint64_t baseLeaf = flatPrefix * la.len;
                            for (std::uint32_t ei = 0; ei < la.len && baseLeaf + ei < lcnt; ++ei) {
                                readArrLeaf(s, static_cast<std::uint32_t>(baseLeaf + ei),
                                            static_cast<int>(k), buf.data(), lb);
                                std::uint64_t elemVal = 0;
                                for (std::uint32_t by = 0; by < copyBytes; ++by)
                                    elemVal |= static_cast<std::uint64_t>(buf[by]) << (8u * by);
                                la.elems[k][ei] = elemVal;
                            }
                        }
                    }
                }
            } else if (fop.kind == grh::op::combArrayUpdate) {
                auto& la = arrVals[ov];
                la.len = pg.valArrayLen[ov];
                la.leafW = pg.valLeafWidth[ov];
                if (const auto it = arrVals.find(fop.aux); it != arrVals.end()) {
                    la = it->second;
                } else {
                    for (std::uint32_t k = 0; k < len; ++k)
                        la.elems[k].assign(la.len, 0);
                }
                const std::uint32_t* shape = pg.flatShapes.data() + pg.valShapeOff[ov];
                const std::uint16_t shapeCnt = pg.valShapeCnt[ov];
                for (std::uint16_t ui = 0; ui < fop.extraCnt; ++ui) {
                    const auto& fu = pg.flatCombUpdates[fop.extraOff + ui];
                    if (!fu.enableOrd || !fu.dataOrd || pg.valArrayLen[fu.dataOrd] > 0)
                        continue;
                    const Word* enP = getP(fu.enableOrd);
                    const std::uint32_t enW = getW(fu.enableOrd);
                    Word enNz = 0;
                    for (std::uint32_t b = 0; b < enW; ++b)
                        enNz |= enP[b];
                    enNz &= validMask;
                    if (!enNz)
                        continue;
                    const Word* datP = getP(fu.dataOrd);
                    const std::uint32_t datW = getW(fu.dataOrd);
                    const std::uint32_t* ixs = pg.flatCombIndices.data() + fu.idxOff;
                    while (enNz) {
                        const int k = std::countr_zero(enNz);
                        enNz &= enNz - 1;
                        std::uint64_t flatIdx = 0;
                        bool inRange = true;
                        for (std::uint16_t ax = 0; ax < fu.idxCnt; ++ax) {
                            const std::uint32_t ixOrd = ixs[ax];
                            const std::uint64_t idxVal = extractLaneU64(getP(ixOrd), getW(ixOrd), k);
                            const std::uint64_t dim = ax < shapeCnt ? shape[ax] : la.len;
                            if (idxVal >= dim) { inRange = false; break; }
                            flatIdx = flatIdx * dim + idxVal;
                        }
                        if (inRange && flatIdx < la.len)
                            la.elems[k][flatIdx] = extractLaneU64(datP, datW, k);
                    }
                }
            }
            continue;
        }

        const std::uint32_t ow = getW(ov);
        if (ow == 0)
            continue;
        Word* dst = outP(ov);

        using namespace grh::op;
        switch (fop.kind) {
        case constant: {
            const std::uint8_t* cb = pg.constPool.data() + fop.extraOff;
            const std::uint32_t maxB = std::min<std::uint32_t>(ow, static_cast<std::uint32_t>(fop.extraCnt) * 8);
            for (std::uint32_t b = 0; b < maxB; ++b)
                dst[b] = ((cb[b / 8] >> (b % 8)) & 1u) ? validMask : Word{0};
            for (std::uint32_t b = maxB; b < ow; ++b)
                dst[b] = 0;
            break;
        }
        case assign: {
            const std::uint32_t a = ins[0];
            if (pg.valArrayLen[a] > 0) {
                if (const auto it = arrVals.find(a); it != arrVals.end()) {
                    const auto& la = it->second;
                    const std::uint32_t lw = la.leafW;
                    for (std::uint32_t k = 0; k < len; ++k) {
                        const Word kBit = Word{1} << k;
                        for (std::uint32_t ei = 0; ei < la.len; ++ei) {
                            const std::uint64_t ev = la.elems[k][ei];
                            const std::uint32_t baseBit = ei * lw;
                            for (std::uint32_t b = 0; b < lw && baseBit + b < ow && b < 64; ++b) {
                                if ((ev >> b) & 1ULL)
                                    dst[baseBit + b] |= kBit;
                            }
                        }
                    }
                }
                break;
            }
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const std::uint32_t m = std::min(ow, aw);
            for (std::uint32_t b = 0; b < m; ++b)
                dst[b] = ap[b];
            const Word fill = (pg.valIsSigned[a] && pg.valIsSigned[ov] && aw > 0) ? ap[aw - 1] : Word{0};
            for (std::uint32_t b = m; b < ow; ++b)
                dst[b] = fill;
            break;
        }
        case bitNot: {
            const std::uint32_t a = ins[0];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            for (std::uint32_t b = 0; b < ow; ++b)
                dst[b] = ((b < aw) ? ~ap[b] : allActiveWord) & validMask;
            break;
        }
        case bitAnd: {
            const std::uint32_t a = ins[0];
            const std::uint32_t b0 = ins[1];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const Word* bp = getP(b0);
            const std::uint32_t bw = getW(b0);
            const bool sgn = pg.valIsSigned[a] && pg.valIsSigned[b0];
            const Word af = (sgn && aw > 0) ? ap[aw - 1] : Word{0};
            const Word bf = (sgn && bw > 0) ? bp[bw - 1] : Word{0};
            for (std::uint32_t b = 0; b < ow; ++b)
                dst[b] = (b < aw ? ap[b] : af) & (b < bw ? bp[b] : bf);
            break;
        }
        case bitOr: {
            const std::uint32_t a = ins[0];
            const std::uint32_t b0 = ins[1];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const Word* bp = getP(b0);
            const std::uint32_t bw = getW(b0);
            const bool sgn = pg.valIsSigned[a] && pg.valIsSigned[b0];
            const Word af = (sgn && aw > 0) ? ap[aw - 1] : Word{0};
            const Word bf = (sgn && bw > 0) ? bp[bw - 1] : Word{0};
            for (std::uint32_t b = 0; b < ow; ++b)
                dst[b] = (b < aw ? ap[b] : af) | (b < bw ? bp[b] : bf);
            break;
        }
        case bitXor:
        case bitXnor: {
            const std::uint32_t a = ins[0];
            const std::uint32_t b0 = ins[1];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const Word* bp = getP(b0);
            const std::uint32_t bw = getW(b0);
            const Word inv = (fop.kind == bitXnor) ? validMask : Word{0};
            for (std::uint32_t b = 0; b < ow; ++b)
                dst[b] = (((b < aw ? ap[b] : Word{0}) ^ (b < bw ? bp[b] : Word{0})) ^ inv) & validMask;
            break;
        }
        case logicNot:
        case reduceNor: {
            const std::uint32_t a = ins[0];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            Word nz = 0;
            for (std::uint32_t b = 0; b < aw; ++b)
                nz |= ap[b];
            dst[0] = (~nz) & validMask;
            break;
        }
        case reduceOr: {
            const std::uint32_t a = ins[0];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            Word nz = 0;
            for (std::uint32_t b = 0; b < aw; ++b)
                nz |= ap[b];
            dst[0] = nz & validMask;
            break;
        }
        case reduceAnd:
        case reduceNand: {
            const std::uint32_t a = ins[0];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            Word all1 = validMask;
            for (std::uint32_t b = 0; b < aw; ++b)
                all1 &= ap[b];
            dst[0] = ((fop.kind == reduceNand) ? ~all1 : all1) & validMask;
            break;
        }
        case reduceXor:
        case reduceXnor: {
            const std::uint32_t a = ins[0];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            Word par = 0;
            for (std::uint32_t b = 0; b < aw; ++b)
                par ^= ap[b];
            dst[0] = ((fop.kind == reduceXnor) ? ~par : par) & validMask;
            break;
        }
        case logicAnd:
        case logicOr: {
            const std::uint32_t a = ins[0];
            const std::uint32_t b0 = ins[1];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const Word* bp = getP(b0);
            const std::uint32_t bw = getW(b0);
            Word anz = 0, bnz = 0;
            for (std::uint32_t b = 0; b < aw; ++b)
                anz |= ap[b];
            for (std::uint32_t b = 0; b < bw; ++b)
                bnz |= bp[b];
            dst[0] = ((fop.kind == logicAnd) ? (anz & bnz) : (anz | bnz)) & validMask;
            break;
        }
        case mux: {
            const std::uint32_t s = ins[0];
            const std::uint32_t a = ins[1];
            const std::uint32_t b0 = ins[2];
            const Word* sp = getP(s);
            const std::uint32_t sw = getW(s);
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const Word* bp = getP(b0);
            const std::uint32_t bw = getW(b0);
            Word sel = 0;
            for (std::uint32_t b = 0; b < sw; ++b)
                sel |= sp[b];
            for (std::uint32_t b = 0; b < ow; ++b) {
                const Word ab = b < aw ? ap[b] : Word{0};
                const Word bb = b < bw ? bp[b] : Word{0};
                dst[b] = ((sel & ab) | (~sel & bb)) & validMask;
            }
            break;
        }
        case eq:
        case caseEq:
        case wildcardEq:
        case ne:
        case caseNe:
        case wildcardNe: {
            const std::uint32_t a = ins[0];
            const std::uint32_t b0 = ins[1];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const Word* bp = getP(b0);
            const std::uint32_t bw = getW(b0);
            const bool sgn = pg.valIsSigned[a] && pg.valIsSigned[b0];
            const Word af = (sgn && aw > 0) ? ap[aw - 1] : Word{0};
            const Word bf = (sgn && bw > 0) ? bp[bw - 1] : Word{0};
            const std::uint32_t mw = std::max(aw, bw);
            Word diff = 0;
            for (std::uint32_t b = 0; b < mw; ++b)
                diff |= (b < aw ? ap[b] : af) ^ (b < bw ? bp[b] : bf);
            const bool isEq = (fop.kind == eq || fop.kind == caseEq || fop.kind == wildcardEq);
            dst[0] = (isEq ? ~diff : diff) & validMask;
            break;
        }
        case lt:
        case le:
        case gt:
        case ge: {
            const std::uint32_t a = ins[0];
            const std::uint32_t b0 = ins[1];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const Word* bp = getP(b0);
            const std::uint32_t bw = getW(b0);
            const bool sgn = pg.valIsSigned[a] && pg.valIsSigned[b0];
            const Word af = (sgn && aw > 0) ? ap[aw - 1] : Word{0};
            const Word bf = (sgn && bw > 0) ? bp[bw - 1] : Word{0};
            const std::uint32_t mw = std::max(aw, bw);
            Word eqBits = validMask;
            Word ltBits = 0;
            for (int b = static_cast<int>(mw) - 1; b >= 0; --b) {
                Word ab = (static_cast<std::uint32_t>(b) < aw) ? ap[b] : af;
                Word bb = (static_cast<std::uint32_t>(b) < bw) ? bp[b] : bf;
                if (sgn && b == static_cast<int>(mw) - 1) {
                    ab = ~ab;
                    bb = ~bb;
                }
                ltBits |= eqBits & (~ab & bb);
                eqBits &= ~(ab ^ bb);
            }
            if (fop.kind == lt)
                dst[0] = ltBits & validMask;
            else if (fop.kind == le)
                dst[0] = (ltBits | eqBits) & validMask;
            else if (fop.kind == gt)
                dst[0] = (~(ltBits | eqBits)) & validMask;
            else
                dst[0] = (~ltBits) & validMask;
            break;
        }
        case add:
        case sub: {
            const std::uint32_t a = ins[0];
            const std::uint32_t b0 = ins[1];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const Word* bp = getP(b0);
            const std::uint32_t bw = getW(b0);
            const bool sgn = pg.valIsSigned[a] && pg.valIsSigned[b0];
            const Word af = (sgn && aw > 0) ? ap[aw - 1] : Word{0};
            const Word bf = (sgn && bw > 0) ? bp[bw - 1] : Word{0};
            const bool isSub = (fop.kind == sub);
            Word carry = isSub ? validMask : Word{0};
            for (std::uint32_t b = 0; b < ow; ++b) {
                const Word ab = b < aw ? ap[b] : af;
                Word bb = b < bw ? bp[b] : bf;
                if (isSub)
                    bb = ~bb;
                const Word p = ab ^ bb;
                dst[b] = (p ^ carry) & validMask;
                carry = (ab & bb) | (p & carry);
            }
            break;
        }
        case sliceStatic: {
            const std::uint32_t a = ins[0];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const std::uint32_t ss = fop.aux;
            for (std::uint32_t b = 0; b < ow; ++b)
                dst[b] = (ss + b < aw) ? ap[ss + b] : Word{0};
            break;
        }
        case concat: {
            std::uint32_t bitPos = 0;
            for (int idx = static_cast<int>(inCnt) - 1; idx >= 0 && bitPos < ow; --idx) {
                const std::uint32_t iv = ins[static_cast<std::size_t>(idx)];
                const Word* ip = getP(iv);
                const std::uint32_t iw = getW(iv);
                for (std::uint32_t b = 0; b < iw && bitPos < ow; ++b)
                    dst[bitPos++] = ip[b];
            }
            break;
        }
        case replicate: {
            const std::uint32_t a = ins[0];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            if (aw > 0) {
                for (std::uint32_t b = 0; b < ow; ++b)
                    dst[b] = ap[b % aw];
            }
            break;
        }
        case shl:
        case lShr:
        case aShr:
        case sliceDynamic: {
            const std::uint32_t a = ins[0];
            const std::uint32_t s = ins[1];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const Word* sp = getP(s);
            const std::uint32_t sw = getW(s);
            const bool sgn = (fop.kind == aShr);
            for (std::uint32_t k = 0; k < len; ++k) {
                const std::uint64_t sh = extractLaneU64(sp, sw, static_cast<int>(k));
                const Word kBit = Word{1} << k;
                const std::uint64_t signB = (sgn && aw > 0) ? ((ap[aw - 1] >> k) & 1ULL) : 0ULL;
                for (std::uint32_t b = 0; b < ow; ++b) {
                    std::uint64_t bitV = 0;
                    if (fop.kind == shl) {
                        if (sh <= b && (b - sh) < aw)
                            bitV = (ap[b - sh] >> k) & 1ULL;
                    } else {
                        if (sh + b < aw)
                            bitV = (ap[sh + b] >> k) & 1ULL;
                        else
                            bitV = signB;
                    }
                    if (bitV)
                        dst[b] |= kBit;
                }
            }
            break;
        }
        case mul:
        case div:
        case mod: {
            const std::uint32_t a = ins[0];
            const std::uint32_t b0 = ins[1];
            const Word* ap = getP(a);
            const std::uint32_t aw = getW(a);
            const Word* bp = getP(b0);
            const std::uint32_t bw = getW(b0);
            for (std::uint32_t k = 0; k < len; ++k) {
                const std::uint64_t av = extractLaneU64(ap, aw, static_cast<int>(k));
                const std::uint64_t bv = extractLaneU64(bp, bw, static_cast<int>(k));
                std::uint64_t rv = 0;
                if (fop.kind == mul)
                    rv = av * bv;
                else if (fop.kind == div)
                    rv = bv ? (av / bv) : 0;
                else
                    rv = bv ? (av % bv) : 0;
                scatterLaneU64(dst, ow, static_cast<int>(k), rv);
            }
            break;
        }
        case registerReadPort:
        case latchReadPort: {
            const std::uint32_t s = fop.aux;
            if (s < pg.nStates && tr.scPlaneOff[s] != noState) {
                const std::uint32_t m = std::min(ow, tr.scWidth[s]);
                const Word* sp = scPlanesPre.data() + tr.scPlaneOff[s];
                for (std::uint32_t b = 0; b < m; ++b)
                    dst[b] = sp[b];
            }
            break;
        }
        case registerReadArrayPort: {
            const std::uint32_t s = fop.aux;
            if (s < pg.nStates && inCnt >= 1) {
                const std::uint32_t fi = tr.stateToField[s];
                if (fi != noState) {
                    const std::uint32_t lb = tr.fieldLeafBytes[fi];
                    const std::uint32_t lcnt = tr.fieldLeafCnt[fi];
                    const auto& dims = pg.stateArrayShape[s];
                    std::vector<std::uint8_t> buf(lb);
                    const std::uint32_t maxB = std::min<std::uint32_t>(ow, lb * 8);
                    for (std::uint32_t k = 0; k < len; ++k) {
                        std::uint64_t flatIdx = 0;
                        bool inRange = true;
                        for (std::uint32_t ax = 0; ax < inCnt; ++ax) {
                            const std::uint32_t ixOrd = ins[ax];
                            const std::uint64_t ix = extractLaneU64(getP(ixOrd), getW(ixOrd), static_cast<int>(k));
                            const std::uint64_t dim = ax < dims.size() ? dims[ax] : lcnt;
                            if (ix >= dim) { inRange = false; break; }
                            flatIdx = flatIdx * dim + ix;
                        }
                        if (inRange && flatIdx < lcnt) {
                            readArrLeaf(s, static_cast<std::uint32_t>(flatIdx), static_cast<int>(k), buf.data(), lb);
                            const Word kBit = Word{1} << k;
                            for (std::uint32_t b = 0; b < maxB; ++b) {
                                if ((buf[b / 8] >> (b % 8)) & 1u)
                                    dst[b] |= kBit;
                            }
                        }
                    }
                }
            }
            break;
        }
        case sliceArray: {
            if (inCnt >= 2) {
                const std::uint32_t baseOrd = ins[0];
                if (const auto it = arrVals.find(baseOrd); it != arrVals.end()) {
                    const std::uint32_t* shape = pg.flatShapes.data() + pg.valShapeOff[baseOrd];
                    const std::uint16_t shapeCnt = pg.valShapeCnt[baseOrd];
                    for (std::uint32_t k = 0; k < len; ++k) {
                        std::uint64_t flatIdx = 0;
                        bool inRange = true;
                        for (std::uint32_t ax = 1; ax < inCnt; ++ax) {
                            const std::uint32_t ixOrd = ins[ax];
                            const std::uint64_t ix = extractLaneU64(getP(ixOrd), getW(ixOrd), static_cast<int>(k));
                            const std::uint64_t dim = (ax - 1) < shapeCnt ? shape[ax - 1] : it->second.len;
                            if (ix >= dim) { inRange = false; break; }
                            flatIdx = flatIdx * dim + ix;
                        }
                        if (inRange && flatIdx < it->second.len)
                            scatterLaneU64(dst, ow, static_cast<int>(k), it->second.elems[k][flatIdx]);
                    }
                }
            }
            break;
        }
        case sim::op::edgeDetect: {
            const std::uint32_t a = ins[0];
            const Word cur = getP(a)[0] & validMask;
            const Word prev0 = pg.valIsClock[a] ? (~cur & Word{1}) : (cur & Word{1});
            const Word prev = (cur << 1) | prev0;
            if (fop.aux == 1)
                dst[0] = (~prev & cur) & validMask;
            else if (fop.aux == 2)
                dst[0] = (prev & ~cur) & validMask;
            else
                dst[0] = (prev ^ cur) & validMask;
            break;
        }
        case sim::op::bitpack: {
            // Low field first: ins[0] occupies bits [0..w0), ins[1] next, etc.
            std::uint32_t bitOff = 0;
            for (std::uint16_t i = 0; i < inCnt && bitOff < ow; ++i) {
                const std::uint32_t a = ins[i];
                const std::uint32_t fw = pg.valWidth[a];
                const std::uint32_t tw = getW(a);
                const Word* ap = getP(a);
                for (std::uint32_t b = 0; b < fw && bitOff < ow; ++b, ++bitOff)
                    dst[bitOff] = (b < tw) ? (ap[b] & validMask) : Word{0};
            }
            break;
        }
        case sim::op::oneHotMux: {
            // ins[0] = N-bit proven at-most-one-hot selector, ins[1..N] = data words.
            if (inCnt >= 2) {
                const std::uint32_t selOrd = ins[0];
                const Word* sp = getP(selOrd);
                const std::uint32_t sw = getW(selOrd);
                const std::uint32_t nArms = std::min<std::uint32_t>(sw, static_cast<std::uint32_t>(inCnt - 1u));
                for (std::uint32_t i = 0; i < nArms; ++i) {
                    const Word sBit = sp[i] & validMask;
                    if (sBit == 0)
                        continue;
                    const std::uint32_t dOrd = ins[1u + i];
                    const Word* dp = getP(dOrd);
                    const std::uint32_t dw = std::min(ow, getW(dOrd));
                    for (std::uint32_t b = 0; b < dw; ++b)
                        dst[b] |= sBit & dp[b];
                }
            }
            break;
        }
        case sim::op::ctz: {
            if (inCnt >= 2) {
                const std::uint32_t a = ins[0];
                const std::uint32_t emptyOrd = ins[1];
                const Word* ap = getP(a);
                const std::uint32_t aw = getW(a);
                Word found = 0;
                for (std::uint32_t i = 0; i < aw; ++i) {
                    const Word bit = ap[i] & validMask;
                    const Word hit = (~found) & bit;
                    found |= bit;
                    if (hit == 0)
                        continue;
                    for (std::uint32_t b = 0; b < ow && b < 32u; ++b) {
                        if ((i >> b) & 1u)
                            dst[b] |= hit;
                    }
                }
                const Word isZero = (~found) & validMask;
                if (isZero) {
                    const Word* ep = getP(emptyOrd);
                    const std::uint32_t ew = std::min(ow, getW(emptyOrd));
                    for (std::uint32_t b = 0; b < ew; ++b)
                        dst[b] |= isZero & ep[b];
                }
            }
            break;
        }
        case sim::op::clz: {
            if (inCnt >= 2) {
                const std::uint32_t a = ins[0];
                const std::uint32_t emptyOrd = ins[1];
                const Word* ap = getP(a);
                const std::uint32_t fullW = pg.valWidth[a];
                const std::uint32_t tw = getW(a);
                Word found = 0;
                for (std::uint32_t k = 0; k < fullW; ++k) {
                    const std::uint32_t bi = fullW - 1u - k;
                    if (bi >= tw)
                        continue;
                    const Word bit = ap[bi] & validMask;
                    const Word hit = (~found) & bit;
                    found |= bit;
                    if (hit == 0)
                        continue;
                    for (std::uint32_t b = 0; b < ow && b < 32u; ++b) {
                        if ((k >> b) & 1u)
                            dst[b] |= hit;
                    }
                }
                const Word isZero = (~found) & validMask;
                if (isZero) {
                    const Word* ep = getP(emptyOrd);
                    const std::uint32_t ew = std::min(ow, getW(emptyOrd));
                    for (std::uint32_t b = 0; b < ew; ++b)
                        dst[b] |= isZero & ep[b];
                }
            }
            break;
        }
        case sim::op::popcount: {
            if (inCnt >= 1) {
                const std::uint32_t a = ins[0];
                const Word* ap = getP(a);
                const std::uint32_t aw = getW(a);
                for (std::uint32_t i = 0; i < aw; ++i) {
                    Word carry = ap[i] & validMask;
                    for (std::uint32_t b = 0; b < ow && carry; ++b) {
                        const Word sum = dst[b] ^ carry;
                        carry = dst[b] & carry;
                        dst[b] = sum;
                    }
                }
            }
            break;
        }
        default:
            break;
        }
    }

    // 4. Compute valQ (truth on valid lanes) and valD (transitions on lanes 1..len-1).
    out.valQ.assign(pg.nVals + 1, 0);
    out.valD.assign(pg.nVals + 1, 0);
    for (std::uint32_t v = 1; v <= pg.nVals; ++v) {
        if (pg.valArrayLen[v] > 0 || pg.valTrackW[v] == 0)
            continue;
        const Word* vp = planes.data() + pg.valPlaneOff[v];
        const std::uint32_t w = pg.valTrackW[v];
        Word q = 0;
        Word d = 0;
        for (std::uint32_t b = 0; b < w; ++b) {
            const Word cur = vp[b] & validMask;
            q |= cur;
            d |= cur ^ (cur << 1);
        }
        out.valQ[v] = q & validMask;
        out.valD[v] = pg.valIsConst[v] ? Word{0} : (d & transMask);
    }

    // 5. Compute raw need opN and local folded opF over flat needOps (zero Graph lookups!).
    out.opN.assign(pg.nOps + 1, 0);
    out.opF.assign(pg.nOps + 1, 0);
    for (const auto& nop : pg.needOps) {
        const std::uint32_t* ins = allIns + nop.inOff;
        Word rawAll = 0;
        for (std::uint16_t i = 0; i < nop.inCnt; ++i) {
            const std::uint32_t vo = ins[i];
            if (vo)
                rawAll |= out.valD[vo];
        }
        out.opN[nop.oOrd] = rawAll & transMask;

        if (nop.isEventOp && nop.inCnt >= 1) {
            const std::uint32_t fireOrd = ins[0];
            const Word fireHit = fireOrd ? out.valQ[fireOrd] : validMask;
            Word act = 0;
            for (std::uint16_t i = 1; i < nop.inCnt; ++i) {
                const std::uint32_t vo = ins[i];
                if (vo)
                    act |= out.valD[vo];
            }
            act &= transMask;
            const Word hit = fireHit & transMask;
            const Word missed = ~hit;
            const Word sum = missed + (act & missed);
            out.opF[nop.oOrd] = hit & (act | sum);
        } else {
            Word f = rawAll;
            if (nop.isReadOp && nop.stateIdx < pg.nStates)
                f |= (out.stateD[nop.stateIdx] << 1);
            out.opF[nop.oOrd] = f & transMask;
        }
    }
}

} // namespace

Model Model::buildBoolDiff(const core::Graph& graph, const BoolDiffOptions& options)
{
    if (options.traces.empty())
        throw std::invalid_argument("BoolDiff model requires at least one -state-trace=PATH");
    if (options.coldFloor < 0.0 || options.coldFloor > 1.0)
        throw std::invalid_argument("BoolDiff -cold-floor must be within [0, 1]");

    auto data = std::make_shared<Data>();
    data->graph = graph.id();
    data->source = ModelSource::BoolDiff;
    data->guideUse = options.guideUse;
    data->coldFloor = options.coldFloor;
    data->dispatchCost = options.dispatchCost;
    data->robustBlendWeight = options.robustBlendWeight;
    data->targetTopology = options.targetTopology;
    data->hwPriors = cost::HwCostPriors::forTopology(options.targetTopology.simThreads,
                                                     options.targetTopology.coresPerCcd);
    data->costEpoch.semanticEpoch = 1;

    const auto valueCount = graph.values().size();
    const auto operationCount = graph.operations().size();
    data->values.slots.reserve(valueCount + 1);
    data->operations.slots.reserve(operationCount + 1);
    data->operationSizes.resize(operationCount + 1, 1);
    data->opZen4BodyTicks.assign(operationCount + 1, 1.0f);
    data->opModeled.assign(operationCount + 1, 0);
    data->opIsEventOp.assign(operationCount + 1, 0);
    data->opIsGatherRead.assign(operationCount + 1, 0);
    data->opIsExternal.assign(operationCount + 1, 0);
    data->opCalMultiplier.assign(operationCount + 1, 1.0f);
    data->opCalConfidence.assign(operationCount + 1, 0.0f);
    data->valHasRecord.assign(valueCount + 1, 0);
    data->opHasRecord.assign(operationCount + 1, 0);

    core::detail::forEachSerializedValue(graph, [&](std::uint32_t ordinal, core::ValueId value) {
        data->values.add(ordinal, value);
        data->valHasRecord[ordinal] = 1;
    });
    core::detail::forEachSerializedOperation(graph, [&](std::uint32_t ordinal, core::OperationId operation) {
        data->operations.add(ordinal, operation);
        data->opHasRecord[ordinal] = 1;
        const auto kind = graph.opKind(operation);
        const auto width = emissionSizeWidth(graph, operation);
        if (const auto sz = estimateEmissionSize(kind, width)) {
            data->operationSizes[ordinal] = *sz;
            data->sizes.try_emplace({kind, width}, *sz);
        }
        const auto z4 = estimateZen4OpCost(graph, operation);
        data->opZen4BodyTicks[ordinal] = static_cast<float>(z4.bodyTicks);
        // Honest validity mask: distinguish accurately modeled ops from truncated/opaque ones.
        bool modeled = true;
        if (z4.width > maxTrackedBits || kind == grh::op::dpicCall || kind == sim::op::dpicCall ||
            kind == grh::op::systemTask || kind == sim::op::systemTask) {
            modeled = false;
        }
        data->opModeled[ordinal] = modeled ? 1 : 0;
        const bool isEv = (kind == sim::op::registerWritePort ||
                           kind == sim::op::registerWriteMaskPort ||
                           kind == sim::op::registerWriteArrayPort ||
                           kind == sim::op::registerWriteArrayMaskPort ||
                           kind == sim::op::systemTask ||
                           kind == sim::op::dpicCall);
        data->opIsEventOp[ordinal] = isEv ? 1 : 0;
        const bool isGather = (kind == grh::op::registerReadPort ||
                               kind == grh::op::registerReadArrayPort ||
                               kind == grh::op::latchReadPort ||
                               kind == grh::op::sliceArray);
        data->opIsGatherRead[ordinal] = isGather ? 1 : 0;
        data->opIsExternal[ordinal] = z4.externalEffect ? 1 : 0;
    });

    const PrecomputedGraph pg = prepareGraph(graph, data->values, data->operations);
    data->valIsConst = pg.valIsConst;

    // 1. Load all traces in parallel (pure file I/O + read-only stateSymToIdx).
    struct LoadedWL {
        SrcTrace trace;
        double weight = 1.0;
        std::vector<std::size_t> selectedBlocks;
        std::size_t validPhases = 0;
        std::size_t validTransitions = 0;
    };
    std::vector<LoadedWL> loaded(options.traces.size());
    for (std::size_t i = 0; i < options.traces.size(); ++i) {
        if (options.traces[i].weight <= 0.0)
            throw std::invalid_argument("BoolDiff trace weight must be positive: " +
                                        options.traces[i].path.string());
        loaded[i].weight = options.traces[i].weight;
    }

    const std::size_t ioThreads = resolveWorkerCount(options.threads, options.traces.size());
    parallelFor(ioThreads, options.traces.size(), [&](std::size_t, std::size_t wi) {
        loaded[wi].trace = loadSrcTrace(options.traces[wi].path, pg.stateSymToIdx,
                                        pg.bitplaneSymToStateBit, pg.stateBitplaneWidth,
                                        pg.piNameToValOrd, pg.nStates);
    });

    // Select blocks deterministically in trace order.
    struct BlockJob {
        std::size_t wlIdx = 0;
        std::size_t blkIdx = 0;
        std::size_t wordIdx = 0;
    };
    std::vector<BlockJob> jobs;
    std::size_t totalWords = 0;
    std::uint32_t lastBlockLen = 64;
    double weightSum = 0.0;
    for (std::size_t wi = 0; wi < loaded.size(); ++wi) {
        auto& wl = loaded[wi];
        std::size_t accumPhases = 0;
        for (std::size_t bi = 0; bi < wl.trace.blocks.size(); ++bi) {
            const auto& blk = wl.trace.blocks[bi];
            if (!options.includeValidationBlocks && blk.isVal != 0)
                continue;
            if (options.sketchPhases > 0 && accumPhases >= options.sketchPhases)
                break;
            wl.selectedBlocks.push_back(bi);
            jobs.push_back({wi, bi, totalWords + wl.selectedBlocks.size() - 1});
            accumPhases += blk.length;
            wl.validPhases += blk.length;
            wl.validTransitions += (blk.length > 0 ? blk.length - 1 : 0);
            lastBlockLen = blk.length;
        }
        if (wl.selectedBlocks.empty())
            invalidTrace(options.traces[wi].path, "no usable sample blocks found in GrhSrc01 trace");
        std::string wlLabel = options.traces[wi].path.stem().string();
        if (wlLabel.empty())
            wlLabel = "wl" + std::to_string(wi);
        data->workloads.push_back({
            totalWords,
            wl.selectedBlocks.size(),
            wl.weight,
            wl.validPhases,
            wl.validTransitions,
            0,
            0,
            0,
            std::move(wlLabel),
        });
        totalWords += wl.selectedBlocks.size();
        weightSum += wl.weight;
    }

    const std::size_t totalSamples = (totalWords == 0) ? 0 : (totalWords - 1) * 64 + lastBlockLen;

    data->explicitWindowChunks.reserve(totalWords);
    for (const auto& job : jobs) {
        const auto len = loaded[job.wlIdx].trace.blocks[job.blkIdx].length;
        data->explicitWindowChunks.push_back({job.wordIdx, phaseMaskForLength(len), true});
    }

    // 2. Evaluate all blocks in parallel with per-worker reusable bit-plane arenas.
    std::vector<BlockWords> blockOut(totalWords);
    const std::size_t evalThreads = resolveWorkerCount(options.threads, jobs.size());
    std::vector<std::vector<Word>> workerPlanes(evalThreads);

    parallelFor(evalThreads, jobs.size(), [&](std::size_t tid, std::size_t j) {
        auto& planes = workerPlanes[tid];
        if (planes.size() != pg.totalPlanes)
            planes.resize(pg.totalPlanes);
        const auto& job = jobs[j];
        evalBlock64(pg, loaded[job.wlIdx].trace, loaded[job.wlIdx].trace.blocks[job.blkIdx],
                    planes, blockOut[job.wordIdx]);
    });
    workerPlanes.clear();
    workerPlanes.shrink_to_fit();

    // Populate phase-conditional transition masks (P0.13: rising vs falling vs exceptional).
    data->validTransWords.resize(totalWords, 0);
    data->risingPhaseWords.resize(totalWords, 0);
    data->fallingPhaseWords.resize(totalWords, 0);
    data->otherPhaseWords.resize(totalWords, 0);
    for (std::size_t w = 0; w < totalWords; ++w) {
        data->validTransWords[w] = blockOut[w].validTransMask;
        data->risingPhaseWords[w] = blockOut[w].risingMask;
        data->fallingPhaseWords[w] = blockOut[w].fallingMask;
        data->otherPhaseWords[w] = blockOut[w].otherMask;
    }
    for (auto& wl : data->workloads) {
        for (std::size_t i = 0; i < wl.wordCount; ++i) {
            const std::size_t wi = wl.wordBegin + i;
            wl.validRising += static_cast<std::size_t>(std::popcount(data->risingPhaseWords[wi]));
            wl.validFalling += static_cast<std::size_t>(std::popcount(data->fallingPhaseWords[wi]));
            wl.validOther += static_cast<std::size_t>(std::popcount(data->otherPhaseWords[wi]));
        }
    }

    // 3. Deterministic parallel striped sparse-row packing for values (changed & conditions).
    const std::size_t packThreads = resolveWorkerCount(options.threads, std::max<std::size_t>(1, pg.nVals / 16384));
    const std::size_t valStripes = std::max<std::size_t>(1, packThreads);
    std::vector<std::vector<Word>> chgChunks(valStripes), condChunks(valStripes);
    SignatureRows changedRows, condRows;
    changedRows.samples = totalSamples;
    changedRows.wordsPerRow = totalWords;
    changedRows.offsets.assign(pg.nVals + 1, totalWords);
    changedRows.offsets[0] = 0;
    condRows.samples = totalSamples;
    condRows.wordsPerRow = totalWords;
    condRows.offsets.assign(pg.nVals + 1, totalWords);
    condRows.offsets[0] = 0;

    data->valToggleBlend.assign(pg.nVals + 1, 1.0f);
    data->valToggleMax.assign(pg.nVals + 1, 1.0f);
    data->valTrueBlend.assign(pg.nVals + 1, 1.0f);

    const std::size_t valChunkSz = (pg.nVals + valStripes - 1) / valStripes;
    parallelFor(valStripes, valStripes, [&](std::size_t, std::size_t si) {
        const std::uint32_t vBeg = static_cast<std::uint32_t>(1 + si * valChunkSz);
        const std::uint32_t vEnd = static_cast<std::uint32_t>(std::min<std::size_t>(pg.nVals + 1, 1 + (si + 1) * valChunkSz));
        if (vBeg >= vEnd)
            return;
        auto& cBuf = chgChunks[si];
        auto& qBuf = condChunks[si];
        std::vector<Word> qRow(totalWords), dRow(totalWords);
        for (std::uint32_t v = vBeg; v < vEnd; ++v) {
            Word anyQ = 0, anyD = 0;
            for (std::size_t w = 0; w < totalWords; ++w) {
                const Word qw = blockOut[w].valQ[v];
                const Word dw = blockOut[w].valD[v];
                qRow[w] = qw;
                dRow[w] = dw;
                anyQ |= qw;
                anyD |= dw;
            }
            if (anyD) {
                changedRows.offsets[v] = cBuf.size(); // relative to stripe start
                cBuf.insert(cBuf.end(), dRow.begin(), dRow.end());
            } else {
                changedRows.offsets[v] = Data::unchanged; // mark zero-row temporarily
            }
            if (anyQ) {
                condRows.offsets[v] = qBuf.size();
                qBuf.insert(qBuf.end(), qRow.begin(), qRow.end());
            } else {
                condRows.offsets[v] = Data::unchanged;
            }

            double qBlend = 0.0, cBlend = 0.0, cMax = 0.0;
            if (anyQ || anyD) {
                for (const auto& wl : data->workloads) {
                    std::size_t qHits = 0, dHits = 0;
                    for (std::size_t i = 0; i < wl.wordCount; ++i) {
                        qHits += std::popcount(qRow[wl.wordBegin + i]);
                        dHits += std::popcount(dRow[wl.wordBegin + i]);
                    }
                    const double qw = wl.validPhases > 0
                        ? static_cast<double>(qHits) / static_cast<double>(wl.validPhases) : 0.0;
                    const double cw = (pg.valIsConst[v] || wl.validTransitions == 0)
                        ? 0.0 : static_cast<double>(dHits) / static_cast<double>(wl.validTransitions);
                    qBlend += wl.weight * qw;
                    cBlend += wl.weight * cw;
                    cMax = std::max(cMax, cw);
                }
            }
            data->valTrueBlend[v] = static_cast<float>(qBlend / weightSum);
            data->valToggleBlend[v] = static_cast<float>(cBlend / weightSum);
            data->valToggleMax[v] = static_cast<float>(cMax);
        }
    });

    // Prefix-sum stripe chunks deterministically into final SignatureRows::words.
    std::vector<std::size_t> chgBase(valStripes + 1, 2 * totalWords);
    std::vector<std::size_t> condBase(valStripes + 1, 2 * totalWords);
    for (std::size_t si = 0; si < valStripes; ++si) {
        chgBase[si + 1] = chgBase[si] + chgChunks[si].size();
        condBase[si + 1] = condBase[si] + condChunks[si].size();
    }
    changedRows.words.resize(chgBase.back(), 0);
    std::fill_n(changedRows.words.begin(), totalWords, allActiveWord);
    condRows.words.resize(condBase.back(), 0);
    std::fill_n(condRows.words.begin(), totalWords, allActiveWord);

    parallelFor(valStripes, valStripes, [&](std::size_t, std::size_t si) {
        if (!chgChunks[si].empty())
            std::memcpy(changedRows.words.data() + chgBase[si], chgChunks[si].data(), chgChunks[si].size() * sizeof(Word));
        if (!condChunks[si].empty())
            std::memcpy(condRows.words.data() + condBase[si], condChunks[si].data(), condChunks[si].size() * sizeof(Word));
        const std::uint32_t vBeg = static_cast<std::uint32_t>(1 + si * valChunkSz);
        const std::uint32_t vEnd = static_cast<std::uint32_t>(std::min<std::size_t>(pg.nVals + 1, 1 + (si + 1) * valChunkSz));
        for (std::uint32_t v = vBeg; v < vEnd; ++v) {
            changedRows.offsets[v] = (changedRows.offsets[v] == Data::unchanged)
                ? totalWords : (chgBase[si] + changedRows.offsets[v]);
            condRows.offsets[v] = (condRows.offsets[v] == Data::unchanged)
                ? totalWords : (condBase[si] + condRows.offsets[v]);
        }
    });
    chgChunks.clear();
    condChunks.clear();

    // 4. Deterministic parallel striped sparse-row packing for operations (needed & opFolded).
    const std::size_t opStripes = std::max<std::size_t>(1, resolveWorkerCount(options.threads, std::max<std::size_t>(1, pg.nOps / 16384)));
    std::vector<std::vector<Word>> needChunks(opStripes), foldChunks(opStripes);
    SignatureRows neededRows, opFolded;
    neededRows.samples = totalSamples;
    neededRows.wordsPerRow = totalWords;
    neededRows.offsets.assign(pg.nOps + 1, totalWords);
    neededRows.offsets[0] = 0;
    opFolded.samples = totalSamples;
    opFolded.wordsPerRow = totalWords;
    opFolded.offsets.assign(pg.nOps + 1, Data::unchanged);

    data->opWakeBlend.assign(pg.nOps + 1, 1.0f);
    data->opWakeMax.assign(pg.nOps + 1, 1.0f);
    data->opFalseWake.assign(pg.nOps + 1, 0.0f);

    const std::size_t opChunkSz = (pg.nOps + opStripes - 1) / opStripes;
    constexpr std::size_t zeroFoldSentinel = Data::unchanged - 1;
    parallelFor(opStripes, opStripes, [&](std::size_t, std::size_t si) {
        const std::uint32_t oBeg = static_cast<std::uint32_t>(1 + si * opChunkSz);
        const std::uint32_t oEnd = static_cast<std::uint32_t>(std::min<std::size_t>(pg.nOps + 1, 1 + (si + 1) * opChunkSz));
        if (oBeg >= oEnd)
            return;
        auto& nBuf = needChunks[si];
        auto& fBuf = foldChunks[si];
        std::vector<Word> nRow(totalWords), fRow(totalWords);
        for (std::uint32_t o = oBeg; o < oEnd; ++o) {
            Word anyN = 0, anyF = 0;
            bool sameNF = true;
            for (std::size_t w = 0; w < totalWords; ++w) {
                const Word nw = blockOut[w].opN[o];
                const Word fw = blockOut[w].opF[o];
                nRow[w] = nw;
                fRow[w] = fw;
                anyN |= nw;
                anyF |= fw;
                if (nw != fw)
                    sameNF = false;
            }
            if (anyN) {
                neededRows.offsets[o] = nBuf.size();
                nBuf.insert(nBuf.end(), nRow.begin(), nRow.end());
            } else {
                neededRows.offsets[o] = Data::unchanged;
            }
            if (!sameNF) {
                if (!anyF) {
                    opFolded.offsets[o] = zeroFoldSentinel;
                } else {
                    opFolded.offsets[o] = fBuf.size();
                    fBuf.insert(fBuf.end(), fRow.begin(), fRow.end());
                }
            }

            const std::uint32_t rv = pg.opPrimaryResult[o];
            double pBlend = 0.0, pMax = 0.0, fwBlend = 0.0;
            if (anyF) {
                for (const auto& wl : data->workloads) {
                    std::size_t fHits = 0, fwHits = 0;
                    for (std::size_t i = 0; i < wl.wordCount; ++i) {
                        const std::size_t wi = wl.wordBegin + i;
                        const Word f = fRow[wi];
                        fHits += std::popcount(f);
                        if (rv)
                            fwHits += std::popcount(f & ~blockOut[wi].valD[rv]);
                    }
                    const double pw = wl.validTransitions > 0
                        ? static_cast<double>(fHits) / static_cast<double>(wl.validTransitions) : 0.0;
                    const double fww = wl.validTransitions > 0
                        ? static_cast<double>(fwHits) / static_cast<double>(wl.validTransitions) : 0.0;
                    pBlend += wl.weight * pw;
                    pMax = std::max(pMax, pw);
                    fwBlend += wl.weight * fww;
                }
            }
            data->opWakeBlend[o] = static_cast<float>(pBlend / weightSum);
            data->opWakeMax[o] = static_cast<float>(pMax);
            data->opFalseWake[o] = static_cast<float>(fwBlend / weightSum);
        }
    });

    std::vector<std::size_t> needBase(opStripes + 1, 2 * totalWords);
    std::vector<std::size_t> foldBase(opStripes + 1, totalWords); // offset 0 = shared all-zero row
    for (std::size_t si = 0; si < opStripes; ++si) {
        needBase[si + 1] = needBase[si] + needChunks[si].size();
        foldBase[si + 1] = foldBase[si] + foldChunks[si].size();
    }
    neededRows.words.resize(needBase.back(), 0);
    std::fill_n(neededRows.words.begin(), totalWords, allActiveWord);
    opFolded.words.resize(foldBase.back(), 0);

    parallelFor(opStripes, opStripes, [&](std::size_t, std::size_t si) {
        if (!needChunks[si].empty())
            std::memcpy(neededRows.words.data() + needBase[si], needChunks[si].data(), needChunks[si].size() * sizeof(Word));
        if (!foldChunks[si].empty())
            std::memcpy(opFolded.words.data() + foldBase[si], foldChunks[si].data(), foldChunks[si].size() * sizeof(Word));
        const std::uint32_t oBeg = static_cast<std::uint32_t>(1 + si * opChunkSz);
        const std::uint32_t oEnd = static_cast<std::uint32_t>(std::min<std::size_t>(pg.nOps + 1, 1 + (si + 1) * opChunkSz));
        for (std::uint32_t o = oBeg; o < oEnd; ++o) {
            neededRows.offsets[o] = (neededRows.offsets[o] == Data::unchanged)
                ? totalWords : (needBase[si] + neededRows.offsets[o]);
            if (opFolded.offsets[o] == zeroFoldSentinel)
                opFolded.offsets[o] = 0;
            else if (opFolded.offsets[o] != Data::unchanged)
                opFolded.offsets[o] += foldBase[si];
        }
    });
    needChunks.clear();
    foldChunks.clear();

    // 5. Pack sparse in-memory stateChanges + blended state change probability.
    SignatureRows stateRows;
    stateRows.samples = totalSamples;
    stateRows.wordsPerRow = totalWords;
    stateRows.offsets.assign(pg.nOps + 1, totalWords);
    stateRows.offsets[0] = 0;
    stateRows.words.resize(2 * totalWords, 0);
    std::fill_n(stateRows.words.begin(), totalWords, allActiveWord);

    std::vector<Word> sRow(totalWords);
    data->stateChangeBlend.reserve(pg.nStates);
    for (std::uint32_t s = 0; s < pg.nStates; ++s) {
        const std::uint32_t declOrd = pg.stateDeclOpOrd[s];
        Word anyS = 0;
        for (std::size_t w = 0; w < totalWords; ++w) {
            const Word sw = blockOut[w].stateD[s];
            sRow[w] = sw;
            anyS |= sw;
        }
        if (anyS) {
            stateRows.offsets[declOrd] = stateRows.words.size();
            stateRows.words.insert(stateRows.words.end(), sRow.begin(), sRow.end());
        }

        double scBlend = 0.0;
        for (std::size_t wi = 0; wi < loaded.size(); ++wi) {
            const auto& wl = data->workloads[wi];
            const auto& tr = loaded[wi].trace;
            std::size_t sHits = 0;
            if (anyS) {
                for (std::size_t i = 0; i < wl.wordCount; ++i)
                    sHits += std::popcount(sRow[wl.wordBegin + i]);
            }
            const double sketchRate = wl.validPhases > 0
                ? static_cast<double>(sHits) / static_cast<double>(wl.validPhases) : 0.0;
            double wlRate = sketchRate;
            const std::uint32_t fi = tr.stateToField[s];
            // stateD already ORs all lane deltas within each phase. Only
            // ordinary declarations have a matching whole-state marginal.
            // Individual lane counters cannot recover their joint distribution.
            if (tr.margPhases > 0 && fi != noState) {
                const double margRate = static_cast<double>(tr.margToggle[fi]) / static_cast<double>(tr.margPhases);
                wlRate = options.stateMarginalWeight * margRate + (1.0 - options.stateMarginalWeight) * sketchRate;
            }
            scBlend += wl.weight * wlRate;
        }
        data->stateChangeBlend.emplace(declOrd, static_cast<float>(scBlend / weightSum));
    }

    data->changed = std::move(changedRows);
    data->conditions = std::move(condRows);
    data->needed = std::move(neededRows);
    data->boolDiffOpFolded = std::move(opFolded);
    data->boolDiffStateChanges = std::move(stateRows);

    Model model;
    model.data_ = std::move(data);
    if (options.portableScenarios > 0)
        model.buildPortableScenarios(options.portableScenarios, &options.targetTopology);
    return model;
}

} // namespace wolvrix::lib::transform::guide
