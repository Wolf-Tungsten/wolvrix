#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_NATIVE_KM1_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_NATIVE_KM1_HPP

// Zero-dependency pure-C++20 deterministic multilevel KM1 hypergraph partitioner.
// Objective: minimize connectivity-1 metric  KM1 = sum_e w_e * (lambda_e - 1),
// subject to max_b weight(b) <= floor((1 + imbalance) * totalWeight / numBlocks).
//
// Architecture:
//   1. Input deduplication + CSR construction + isolated (degree-0) vertex stripping.
//   2. Multilevel O(pins) Bipartite Louvain community detection (modularity Q on V U E).
//   3. Dynamic live-cluster heavy-edge agglomerative coarsening (NoWeightPenalty,
//      BestPreferUnmatched, ~2.2x smooth shrink per level, 64-bit hash dedup),
//      asymmetric between Cycle 0 (~48*k coarsest, maxBlockW/6 cap) and V-cycles
//      (~16*k coarsest, maxBlockW/4 cap).
//   4. Coarsest-level 24-start parallel initial partitioning (20 Multilevel Recursive
//      Bisection + 4 Direct k-way GHG) with top-4 deep k-way refinement.
//   5. Uncoarsening refinement at every level:
//      - Active-boundary JET negative-gain wave refinement + afterburner + rebalance;
//      - Active-boundary k-way Label Propagation (with zero-gain load balancing);
//      - In-place Pairwise 2-way FM on active cut block pairs (a, b);
//      - Global k-way FM on coarse/medium levels.
//   6. 2 parallel Cycle-0 starts + up to 2 constrained V-cycles (partition-preserving
//      coarsening + coarsest-level submodule refinement + full uncoarsening), followed
//      by optimal LPT packing of isolated vertices and block-ID canonicalization.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <mutex>
#include <numeric>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::partition {

namespace detail_native_km1 {

struct SplitMix64 {
    std::uint64_t state;

    explicit SplitMix64(std::uint64_t seed) noexcept
        : state(seed ^ 0x9e3779b97f4a7c15ULL) {}

    std::uint64_t next() noexcept {
        std::uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }

    std::size_t nextBounded(std::size_t n) noexcept {
        return n <= 1 ? 0 : static_cast<std::size_t>(next() % n);
    }
};

template <typename T>
inline void deterministicShuffle(std::vector<T>& v, SplitMix64& rng) {
    for (std::size_t i = v.size(); i > 1; --i) {
        const std::size_t j = rng.nextBounded(i);
        std::swap(v[i - 1], v[j]);
    }
}

struct CompactHg {
    std::uint32_t nv = 0;
    std::uint32_t ne = 0;
    std::uint64_t totalW = 0;
    std::vector<std::uint64_t> vw;
    std::vector<std::uint64_t> ew;
    std::vector<std::uint32_t> eOff;
    std::vector<std::uint32_t> ePins;
    std::vector<std::uint32_t> vOff;
    std::vector<std::uint32_t> vEdges;
};

inline void buildVertexCsr(CompactHg& hg) {
    hg.vOff.assign(static_cast<std::size_t>(hg.nv) + 1, 0);
    for (std::uint32_t e = 0; e < hg.ne; ++e) {
        for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
            ++hg.vOff[hg.ePins[i] + 1];
        }
    }
    for (std::uint32_t v = 0; v < hg.nv; ++v) {
        hg.vOff[v + 1] += hg.vOff[v];
    }
    hg.vEdges.resize(hg.vOff[hg.nv]);
    std::vector<std::uint32_t> cur = hg.vOff;
    for (std::uint32_t e = 0; e < hg.ne; ++e) {
        for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
            const std::uint32_t v = hg.ePins[i];
            hg.vEdges[cur[v]++] = e;
        }
    }
}

inline std::uint64_t hashSortedPins(const std::uint32_t* data, std::size_t len) noexcept {
    std::uint64_t h = 0x517cc1b727220a95ULL ^ (static_cast<std::uint64_t>(len) * 0x9e3779b97f4a7c15ULL);
    for (std::size_t i = 0; i < len; ++i) {
        std::uint64_t x = static_cast<std::uint64_t>(data[i]) + 0x9e3779b97f4a7c15ULL;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        h ^= x ^ (h << 6) ^ (h >> 2);
    }
    return h == 0 ? 1ULL : h;
}

struct EdgeDedupTable {
    struct Slot {
        std::uint64_t hash = 0;
        std::uint32_t edgeId = UINT32_MAX;
    };
    std::vector<Slot> slots;
    std::size_t mask = 0;

    explicit EdgeDedupTable(std::size_t expectedEdges) {
        std::size_t cap = 16;
        const std::size_t target = std::max<std::size_t>(16, expectedEdges * 2 + 8);
        while (cap < target) cap <<= 1;
        slots.resize(cap);
        mask = cap - 1;
    }

    void insertOrMerge(const std::vector<std::uint32_t>& sortedPins,
                       std::uint64_t weight,
                       CompactHg& out) {
        const std::size_t len = sortedPins.size();
        if (len < 2) return;
        const std::uint64_t h = hashSortedPins(sortedPins.data(), len);
        std::size_t pos = static_cast<std::size_t>(h) & mask;
        while (true) {
            Slot& s = slots[pos];
            if (s.edgeId == UINT32_MAX) {
                const std::uint32_t eid = static_cast<std::uint32_t>(out.ew.size());
                s.hash = h;
                s.edgeId = eid;
                out.ePins.insert(out.ePins.end(), sortedPins.begin(), sortedPins.end());
                out.eOff.push_back(static_cast<std::uint32_t>(out.ePins.size()));
                out.ew.push_back(weight);
                return;
            }
            if (s.hash == h) {
                const std::uint32_t eid = s.edgeId;
                const std::uint32_t b0 = out.eOff[eid];
                const std::uint32_t b1 = out.eOff[eid + 1];
                if (static_cast<std::size_t>(b1 - b0) == len &&
                    std::equal(sortedPins.begin(), sortedPins.end(), out.ePins.begin() + b0)) {
                    out.ew[eid] += weight;
                    return;
                }
            }
            pos = (pos + 1) & mask;
        }
    }
};

inline CompactHg buildInitialHg(
    std::size_t numVertices,
    std::span<const std::size_t> hyperedgeOffsets,
    std::span<const std::uint32_t> pins,
    std::span<const std::int32_t> edgeWeights,
    std::span<const std::int32_t> vertexWeights) {
    CompactHg hg;
    hg.nv = static_cast<std::uint32_t>(numVertices);
    hg.vw.resize(numVertices);
    hg.totalW = 0;
    for (std::size_t v = 0; v < numVertices; ++v) {
        const std::uint64_t w = static_cast<std::uint64_t>(std::max<std::int32_t>(1, vertexWeights[v]));
        hg.vw[v] = w;
        hg.totalW += w;
    }

    const std::size_t rawNe = edgeWeights.size();
    hg.eOff.reserve(rawNe + 1);
    hg.eOff.push_back(0);
    hg.ePins.reserve(pins.size());
    hg.ew.reserve(rawNe);

    EdgeDedupTable dedup(rawNe);
    std::vector<std::uint32_t> tmp;
    for (std::size_t e = 0; e < rawNe; ++e) {
        const std::size_t b0 = hyperedgeOffsets[e];
        const std::size_t b1 = hyperedgeOffsets[e + 1];
        if (b1 <= b0 + 1) continue;
        tmp.clear();
        tmp.reserve(b1 - b0);
        for (std::size_t i = b0; i < b1; ++i) {
            if (pins[i] < numVertices) tmp.push_back(pins[i]);
        }
        if (tmp.size() < 2) continue;
        std::sort(tmp.begin(), tmp.end());
        tmp.erase(std::unique(tmp.begin(), tmp.end()), tmp.end());
        if (tmp.size() < 2) continue;
        const std::uint64_t w = static_cast<std::uint64_t>(std::max<std::int32_t>(1, edgeWeights[e]));
        dedup.insertOrMerge(tmp, w, hg);
    }
    hg.ne = static_cast<std::uint32_t>(hg.ew.size());
    buildVertexCsr(hg);
    return hg;
}

template <typename Fn>
inline void runParallelBounded(std::size_t nThreads, std::size_t count, Fn&& fn) {
    const std::size_t workers = std::min<std::size_t>(std::max<std::size_t>(1, nThreads), count);
    if (workers <= 1) {
        for (std::size_t i = 0; i < count; ++i) fn(i);
        return;
    }
    std::mutex errMu;
    std::exception_ptr firstErr;
    auto runStripe = [&](std::size_t stripe) {
        try {
            for (std::size_t i = stripe; i < count; i += workers) fn(i);
        } catch (...) {
            std::lock_guard<std::mutex> lock(errMu);
            if (!firstErr) firstErr = std::current_exception();
        }
    };
    {
        std::vector<std::jthread> pool;
        pool.reserve(workers - 1);
        for (std::size_t t = 1; t < workers; ++t) {
            pool.emplace_back(runStripe, t);
        }
        runStripe(0);
    }
    if (firstErr) std::rethrow_exception(firstErr);
}

inline bool validateNativeKm1Inputs(
    std::size_t numVertices,
    std::span<const std::size_t> hyperedgeOffsets,
    std::span<const std::uint32_t> pins,
    std::span<const std::int32_t> edgeWeights,
    std::span<const std::int32_t> vertexWeights,
    std::size_t numBlocks,
    double imbalance,
    std::string& error) {
    constexpr std::size_t kMaxDim = std::size_t{1} << 30;
    constexpr std::size_t kMaxPins = static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max() / 2);
    if (!std::isfinite(imbalance) ||
        numBlocks > kMaxDim ||
        numVertices > kMaxDim ||
        edgeWeights.size() > kMaxDim ||
        pins.size() > kMaxPins ||
        vertexWeights.size() != numVertices ||
        hyperedgeOffsets.size() != edgeWeights.size() + 1 ||
        hyperedgeOffsets.front() != 0 ||
        hyperedgeOffsets.back() != pins.size() ||
        !std::is_sorted(hyperedgeOffsets.begin(), hyperedgeOffsets.end())) {
        error = "Invalid hypergraph buffer dimensions";
        return false;
    }
    return true;
}

inline std::uint64_t computeNominalMaxBlockW(std::uint64_t totalW, std::uint32_t k, double imbalance) noexcept {
    if (k == 0) return totalW;
    const double eps = (std::isfinite(imbalance) && imbalance > 0.0) ? imbalance : 0.0;
    const std::uint64_t ceilAvg = (totalW + k - 1) / k;
    const double rawCap = (1.0 + eps) * static_cast<double>(totalW) / static_cast<double>(k) + 1e-9;
    if (!std::isfinite(rawCap) || rawCap >= static_cast<double>(totalW))
        return std::max<std::uint64_t>(ceilAvg, totalW);
    const std::uint64_t cap = static_cast<std::uint64_t>(std::floor(rawCap));
    return std::max<std::uint64_t>(ceilAvg, cap);
}

inline std::uint64_t evaluateKm1(const CompactHg& hg,
                                 const std::vector<std::uint32_t>& part,
                                 std::uint32_t k) {
    std::uint64_t km1 = 0;
    if (k <= 64) {
        for (std::uint32_t e = 0; e < hg.ne; ++e) {
            std::uint64_t mask = 0;
            for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
                mask |= (std::uint64_t{1} << part[hg.ePins[i]]);
            }
            const int pop = std::popcount(mask);
            if (pop > 1) km1 += hg.ew[e] * static_cast<std::uint64_t>(pop - 1);
        }
        return km1;
    }
    std::vector<std::uint32_t> mark(k, 0);
    std::uint32_t stamp = 0;
    for (std::uint32_t e = 0; e < hg.ne; ++e) {
        if (++stamp == 0) {
            std::fill(mark.begin(), mark.end(), 0);
            stamp = 1;
        }
        std::uint32_t lambda = 0;
        for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
            const std::uint32_t b = part[hg.ePins[i]];
            if (mark[b] != stamp) {
                mark[b] = stamp;
                ++lambda;
            }
        }
        if (lambda > 1) km1 += hg.ew[e] * static_cast<std::uint64_t>(lambda - 1);
    }
    return km1;
}

// ============================================================================
// Multilevel O(pins) Bipartite Louvain Community Detection (KaHyPar-CA style)
// Builds bipartite graph G = (V U E) where pin (v, e) has undirected weight
// w(v, e) = ew[e] / |e| (so 100% of hyperedges participate in O(pins) time!).
// Runs 2 levels of Louvain modularity maximization and projects communities
// back to V.
// ============================================================================
inline std::vector<std::uint32_t> detectBipartiteLouvainCommunities(const CompactHg& hg,
                                                                    std::uint64_t maxBlockW,
                                                                    SplitMix64& rng) {
    const std::uint32_t nv = hg.nv;
    const std::uint32_t ne = hg.ne;
    std::vector<std::uint32_t> vComm(nv);
    std::iota(vComm.begin(), vComm.end(), 0);
    if (nv < 256 || ne == 0) return vComm;

    const std::size_t N = static_cast<std::size_t>(nv) + static_cast<std::size_t>(ne);
    // Bipartite CSR: nodes [0..nv-1] are vertices, [nv..nv+ne-1] are hyperedges.
    std::vector<std::size_t> adjOff(N + 1, 0);
    for (std::uint32_t v = 0; v < nv; ++v) adjOff[v + 1] = hg.vOff[v + 1] - hg.vOff[v];
    for (std::uint32_t e = 0; e < ne; ++e) adjOff[static_cast<std::size_t>(nv) + e + 1] = hg.eOff[e + 1] - hg.eOff[e];
    for (std::size_t i = 0; i < N; ++i) adjOff[i + 1] += adjOff[i];

    const std::size_t totalAdj = adjOff[N];
    std::vector<std::uint32_t> adjNbr(totalAdj);
    std::vector<double> adjW(totalAdj);
    std::vector<double> nodeVol(N, 0.0);
    std::vector<std::uint64_t> nodeVW(N, 0);
    for (std::uint32_t v = 0; v < nv; ++v) nodeVW[v] = hg.vw[v];

    std::vector<double> edgePinW(ne, 0.0);
    double totalVol = 0.0;
    for (std::uint32_t e = 0; e < ne; ++e) {
        const std::uint32_t sz = hg.eOff[e + 1] - hg.eOff[e];
        // Hybrid weight: ew / |e| gives every hyperedge total incident weight ew[e]
        const double pw = static_cast<double>(hg.ew[e]) / static_cast<double>(std::max<std::uint32_t>(1, sz));
        edgePinW[e] = pw;
        std::size_t pos = adjOff[static_cast<std::size_t>(nv) + e];
        for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
            adjNbr[pos] = hg.ePins[i];
            adjW[pos] = pw;
            ++pos;
        }
        nodeVol[static_cast<std::size_t>(nv) + e] = pw * static_cast<double>(sz);
        totalVol += nodeVol[static_cast<std::size_t>(nv) + e];
    }
    for (std::uint32_t v = 0; v < nv; ++v) {
        std::size_t pos = adjOff[v];
        double vol = 0.0;
        for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
            const std::uint32_t e = hg.vEdges[ie];
            const double pw = edgePinW[e];
            adjNbr[pos] = nv + e;
            adjW[pos] = pw;
            vol += pw;
            ++pos;
        }
        nodeVol[v] = vol;
        totalVol += vol;
    }
    if (totalVol <= 0.0) return vComm;

    const std::uint64_t maxCommW = std::max<std::uint64_t>(1, maxBlockW * 2 / 3);

    auto runLouvainLevel = [&](std::size_t curN,
                               const std::vector<std::size_t>& off,
                               const std::vector<std::uint32_t>& nbr,
                               const std::vector<double>& w,
                               const std::vector<double>& vol,
                               const std::vector<std::uint64_t>& vw,
                               double totVol,
                               int maxPasses) -> std::vector<std::uint32_t> {
        const double invTotVol = 1.0 / totVol;
        std::vector<std::uint32_t> comm(curN);
        std::iota(comm.begin(), comm.end(), 0);
        std::vector<double> cVol = vol;
        std::vector<std::uint64_t> cVW = vw;
        std::vector<std::uint32_t> order(curN);
        std::iota(order.begin(), order.end(), 0);

        std::vector<double> kToC(curN, 0.0);
        std::vector<std::uint32_t> seen(curN, 0);
        std::vector<std::uint32_t> touched;
        touched.reserve(128);
        std::uint32_t stamp = 0;

        for (int pass = 0; pass < maxPasses; ++pass) {
            deterministicShuffle(order, rng);
            std::size_t moved = 0;
            for (std::uint32_t u : order) {
                const double vu = vol[u];
                if (vu <= 0.0) continue;
                const std::uint32_t curC = comm[u];
                const std::uint64_t wu = vw[u];

                if (++stamp == 0) {
                    std::fill(seen.begin(), seen.end(), 0);
                    stamp = 1;
                }
                touched.clear();
                for (std::size_t i = off[u]; i < off[u + 1]; ++i) {
                    const std::uint32_t v = nbr[i];
                    if (v == u) continue;
                    const std::uint32_t c = comm[v];
                    if (seen[c] != stamp) {
                        seen[c] = stamp;
                        kToC[c] = 0.0;
                        touched.push_back(c);
                    }
                    kToC[c] += w[i];
                }
                if (touched.empty()) continue;

                const double curVolExcl = cVol[curC] - vu;
                const double kCur = (seen[curC] == stamp) ? kToC[curC] : 0.0;
                const double baseQ = kCur - vu * curVolExcl * invTotVol;

                std::uint32_t bestC = curC;
                double bestQ = baseQ;
                for (std::uint32_t c : touched) {
                    if (c == curC) continue;
                    if (wu > 0 && cVW[c] + wu > maxCommW) continue;
                    const double q = kToC[c] - vu * cVol[c] * invTotVol;
                    if (q > bestQ + 1e-12) {
                        bestQ = q;
                        bestC = c;
                    }
                }
                if (bestC != curC) {
                    cVol[curC] -= vu;
                    cVol[bestC] += vu;
                    cVW[curC] -= wu;
                    cVW[bestC] += wu;
                    comm[u] = bestC;
                    ++moved;
                }
            }
            if (moved * 50 < curN) break;
        }
        return comm;
    };

    // Level 0 Louvain on bipartite graph (3 passes, O(pins))
    std::vector<std::uint32_t> comm0 = runLouvainLevel(N, adjOff, adjNbr, adjW, nodeVol, nodeVW, totalVol, 3);

    // Compact communities and run Level 1 Louvain to merge fine communities into real RTL modules!
    std::vector<std::uint32_t> remap(N, UINT32_MAX);
    std::uint32_t nC1 = 0;
    for (std::uint32_t u = 0; u < N; ++u) {
        const std::uint32_t c = comm0[u];
        if (remap[c] == UINT32_MAX) remap[c] = nC1++;
        comm0[u] = remap[c];
    }

    if (nC1 < N && nC1 >= 16) {
        std::vector<double> vol1(nC1, 0.0);
        std::vector<std::uint64_t> vw1(nC1, 0);
        for (std::uint32_t u = 0; u < N; ++u) {
            vol1[comm0[u]] += nodeVol[u];
            vw1[comm0[u]] += nodeVW[u];
        }
        // Build contracted undirected edge list via per-community bucket sort
        std::vector<std::pair<std::uint32_t, double>> tmpEdges;
        std::vector<std::vector<std::uint32_t>> members(nC1);
        for (std::uint32_t u = 0; u < N; ++u) members[comm0[u]].push_back(u);

        std::vector<std::size_t> off1(static_cast<std::size_t>(nC1) + 1, 0);
        std::vector<std::uint32_t> nbr1;
        std::vector<double> w1;
        nbr1.reserve(totalAdj / 2 + 64);
        w1.reserve(totalAdj / 2 + 64);

        std::vector<double> accW(nC1, 0.0);
        std::vector<std::uint32_t> seen(nC1, 0);
        std::vector<std::uint32_t> touched;
        std::uint32_t stamp = 0;
        for (std::uint32_t c = 0; c < nC1; ++c) {
            if (++stamp == 0) {
                std::fill(seen.begin(), seen.end(), 0);
                stamp = 1;
            }
            touched.clear();
            for (std::uint32_t u : members[c]) {
                for (std::size_t i = adjOff[u]; i < adjOff[u + 1]; ++i) {
                    const std::uint32_t d = comm0[adjNbr[i]];
                    if (d == c) continue;
                    if (seen[d] != stamp) {
                        seen[d] = stamp;
                        accW[d] = 0.0;
                        touched.push_back(d);
                    }
                    accW[d] += adjW[i];
                }
            }
            for (std::uint32_t d : touched) {
                nbr1.push_back(d);
                w1.push_back(accW[d]);
            }
            off1[c + 1] = nbr1.size();
        }

        const auto comm1 = runLouvainLevel(nC1, off1, nbr1, w1, vol1, vw1, totalVol, 3);
        for (std::uint32_t v = 0; v < nv; ++v) vComm[v] = comm1[comm0[v]];
    } else {
        for (std::uint32_t v = 0; v < nv; ++v) vComm[v] = comm0[v];
    }
    return vComm;
}

// ============================================================================
// Heavy-Edge Agglomerative Coarsening (100% deterministic, dynamic live-cluster
// merging with heavy-edge-first priority, NoWeightPenalty, BestPreferUnmatched,
// ~2.2x smooth shrink per level, 64-bit hash parallel hyperedge deduplication).
// ============================================================================
inline bool coarsenOneLevel(
    const CompactHg& hg,
    std::uint64_t maxClusterW,
    std::uint64_t heavySingletonCap,
    const std::vector<std::uint32_t>* community,
    const std::vector<std::uint32_t>* fixedPart,
    SplitMix64& rng,
    std::size_t /*solverThreads*/,
    CompactHg& coarseHg,
    std::vector<std::uint32_t>& mapping,
    std::vector<std::uint32_t>* coarseCommOut,
    std::vector<std::uint32_t>* coarsePartOut) {
    const std::uint32_t n = hg.nv;
    mapping.assign(n, UINT32_MAX);
    if (n <= 2) return false;

    std::uint64_t sumEw = 0;
    for (std::uint32_t e = 0; e < hg.ne; ++e) sumEw += hg.ew[e];
    const std::uint64_t avgEw = std::max<std::uint64_t>(1, sumEw / std::max<std::uint32_t>(1, hg.ne));
    const std::uint64_t heavyEdgeThresh = std::max<std::uint64_t>(64, avgEw * 6);
    const std::uint32_t fastMaxEdge = (n > 30000) ? 64u : 128u;
    const std::uint32_t heavyMaxEdge = 256u;

    std::vector<std::uint32_t> order(n);
    std::iota(order.begin(), order.end(), 0);
    deterministicShuffle(order, rng);

    std::vector<double> scores(n, 0.0);
    std::vector<std::uint32_t> seen(n, 0);
    std::vector<std::uint32_t> touched;
    touched.reserve(256);
    std::uint32_t stamp = 0;

    std::vector<std::uint32_t> rep(n);
    std::iota(rep.begin(), rep.end(), 0);
    std::vector<std::uint64_t> repW = hg.vw;
    std::vector<std::uint32_t> repSz(n, 1);
    std::vector<std::uint8_t> merged(n, 0);

    // Smooth ~2.2x shrink per level (matches Mt-KaHyPar c-max-shrink-factor=2.5)
    const std::uint32_t targetMinClusters = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(n * 0.44));
    std::uint32_t liveClusters = n;

    auto canMergeInto = [&](std::uint64_t wu, std::uint64_t wc) noexcept -> bool {
        if (wc + wu <= maxClusterW) return true;
        if (wc > maxClusterW && wu <= maxClusterW / 4 && wc + wu <= heavySingletonCap) return true;
        return false;
    };

    for (std::uint32_t u : order) {
        if (merged[u] || repSz[u] > 1) continue;
        if (liveClusters <= targetMinClusters) break;
        const std::uint64_t wu = repW[u];
        if (wu > maxClusterW) continue;

        if (++stamp == 0) {
            std::fill(seen.begin(), seen.end(), 0);
            stamp = 1;
        }
        touched.clear();
        const std::uint32_t uPart = fixedPart ? (*fixedPart)[u] : 0;
        const std::uint32_t uComm = community ? (*community)[u] : 0;

        for (std::uint32_t ie = hg.vOff[u]; ie < hg.vOff[u + 1]; ++ie) {
            const std::uint32_t e = hg.vEdges[ie];
            const std::uint32_t b0 = hg.eOff[e], b1 = hg.eOff[e + 1];
            const std::uint32_t sz = b1 - b0;
            if (sz < 2) continue;
            if (sz > fastMaxEdge && !(sz <= heavyMaxEdge && hg.ew[e] >= heavyEdgeThresh)) continue;
            const double wTerm = static_cast<double>(hg.ew[e]) / static_cast<double>(sz - 1);
            for (std::uint32_t p = b0; p < b1; ++p) {
                const std::uint32_t v = hg.ePins[p];
                if (v == u) continue;
                const std::uint32_t c = rep[v];
                if (c == u) continue;
                if (fixedPart && (*fixedPart)[c] != uPart) continue;
                if (community && (*community)[c] != uComm) continue;
                if (!canMergeInto(wu, repW[c])) continue;
                if (seen[c] != stamp) {
                    seen[c] = stamp;
                    scores[c] = 0.0;
                    touched.push_back(c);
                }
                scores[c] += wTerm;
            }
        }
        if (touched.empty()) continue;

        // BestRatingPreferringUnmatched (exact KaHyPar / Mt-KaHyPar acceptance criterion)
        std::uint32_t bestUnmatched = UINT32_MAX;
        double bestUnmScore = -1.0;
        std::uint32_t bestAny = UINT32_MAX;
        double bestAnyScore = -1.0;

        for (std::uint32_t c : touched) {
            const double sc = scores[c];
            if (sc > bestAnyScore + 1e-12 ||
                (std::abs(sc - bestAnyScore) <= 1e-12 &&
                 (bestAny == UINT32_MAX || repW[c] < repW[bestAny]))) {
                bestAnyScore = sc;
                bestAny = c;
            }
            if (repSz[c] == 1) {
                if (sc > bestUnmScore + 1e-12 ||
                    (std::abs(sc - bestUnmScore) <= 1e-12 &&
                     (bestUnmatched == UINT32_MAX || repW[c] < repW[bestUnmatched]))) {
                    bestUnmScore = sc;
                    bestUnmatched = c;
                }
            }
        }
        std::uint32_t bestC = bestAny;
        if (bestUnmatched != UINT32_MAX && bestUnmScore >= bestAnyScore * 0.999999) {
            bestC = bestUnmatched;
        }
        if (bestC != UINT32_MAX) {
            rep[u] = bestC;
            repW[bestC] += wu;
            repSz[bestC] += 1;
            merged[u] = 1;
            --liveClusters;
        }
    }

    for (std::uint32_t v = 0; v < n; ++v) {
        std::uint32_t r = rep[v];
        while (rep[r] != r) r = rep[r];
        rep[v] = r;
    }

    std::vector<std::uint64_t> cWeight;
    std::vector<std::uint32_t> cComm;
    std::vector<std::uint32_t> cPart;
    cWeight.reserve(liveClusters + 16);
    if (community) cComm.reserve(liveClusters + 16);
    if (fixedPart) cPart.reserve(liveClusters + 16);

    std::vector<std::uint32_t> remap(n, UINT32_MAX);
    std::uint32_t nextCid = 0;
    for (std::uint32_t v = 0; v < n; ++v) {
        const std::uint32_t r = rep[v];
        if (remap[r] == UINT32_MAX) {
            remap[r] = nextCid++;
            cWeight.push_back(repW[r]);
            if (community) cComm.push_back((*community)[r]);
            if (fixedPart) cPart.push_back((*fixedPart)[r]);
        }
        mapping[v] = remap[r];
    }

    if (nextCid >= n || nextCid > static_cast<std::uint32_t>(n * 0.99)) {
        return false;
    }

    coarseHg = CompactHg{};
    coarseHg.nv = nextCid;
    coarseHg.totalW = hg.totalW;
    coarseHg.vw = std::move(cWeight);
    coarseHg.eOff.reserve(hg.ne + 1);
    coarseHg.eOff.push_back(0);
    coarseHg.ePins.reserve(hg.ePins.size());
    coarseHg.ew.reserve(hg.ne);

    EdgeDedupTable dedup(hg.ne);
    std::vector<std::uint32_t> tmp;
    for (std::uint32_t e = 0; e < hg.ne; ++e) {
        const std::uint32_t b0 = hg.eOff[e], b1 = hg.eOff[e + 1];
        tmp.clear();
        tmp.reserve(b1 - b0);
        for (std::uint32_t i = b0; i < b1; ++i) tmp.push_back(mapping[hg.ePins[i]]);
        std::sort(tmp.begin(), tmp.end());
        tmp.erase(std::unique(tmp.begin(), tmp.end()), tmp.end());
        if (tmp.size() >= 2) dedup.insertOrMerge(tmp, hg.ew[e], coarseHg);
    }
    coarseHg.ne = static_cast<std::uint32_t>(coarseHg.ew.size());
    buildVertexCsr(coarseHg);
    if (coarseCommOut) *coarseCommOut = std::move(cComm);
    if (coarsePartOut) *coarsePartOut = std::move(cPart);
    return true;
}

// ============================================================================
// Exact Incremental k-way KM1 Refiner
// ============================================================================
struct KWayRefiner {
    const CompactHg& hg;
    std::uint32_t k;
    std::uint64_t nominalMaxW;
    bool useDense;

    std::vector<std::uint32_t> part;
    std::vector<std::uint64_t> blockW;
    std::vector<std::uint32_t> blockCnt;
    std::uint64_t curKm1 = 0;

    std::vector<std::uint32_t> pinCount;
    std::vector<std::uint64_t> edgeMask;
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> sparsePins;

    std::vector<std::uint64_t> connBuf;
    std::vector<std::uint32_t> connStamp;
    std::vector<std::uint32_t> touchedBlocks;
    std::uint32_t gStamp = 0;

    KWayRefiner(const CompactHg& h, std::uint32_t numBlocks, std::uint64_t maxW,
                std::vector<std::uint32_t> initPart)
        : hg(h),
          k(numBlocks),
          nominalMaxW(maxW),
          useDense(numBlocks <= 64),
          part(std::move(initPart)),
          blockW(numBlocks, 0),
          blockCnt(numBlocks, 0),
          connBuf(numBlocks, 0),
          connStamp(numBlocks, 0) {
        rebuildState();
    }

    void rebuildState() {
        std::fill(blockW.begin(), blockW.end(), 0);
        std::fill(blockCnt.begin(), blockCnt.end(), 0);
        curKm1 = 0;
        for (std::uint32_t v = 0; v < hg.nv; ++v) {
            const std::uint32_t b = part[v];
            blockW[b] += hg.vw[v];
            ++blockCnt[b];
        }
        if (useDense) {
            pinCount.assign(static_cast<std::size_t>(hg.ne) * k, 0);
            edgeMask.assign(hg.ne, 0);
            for (std::uint32_t e = 0; e < hg.ne; ++e) {
                std::uint64_t m = 0;
                const std::size_t base = static_cast<std::size_t>(e) * k;
                for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
                    const std::uint32_t b = part[hg.ePins[i]];
                    ++pinCount[base + b];
                    m |= (std::uint64_t{1} << b);
                }
                edgeMask[e] = m;
                const int pop = std::popcount(m);
                if (pop > 1) curKm1 += hg.ew[e] * static_cast<std::uint64_t>(pop - 1);
            }
        } else {
            sparsePins.assign(hg.ne, {});
            for (std::uint32_t e = 0; e < hg.ne; ++e) {
                auto& sp = sparsePins[e];
                for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
                    const std::uint32_t b = part[hg.ePins[i]];
                    bool found = false;
                    for (auto& kv : sp) {
                        if (kv.first == b) {
                            ++kv.second;
                            found = true;
                            break;
                        }
                    }
                    if (!found) sp.push_back({b, 1});
                }
                if (sp.size() > 1) curKm1 += hg.ew[e] * static_cast<std::uint64_t>(sp.size() - 1);
            }
        }
    }

    inline bool isBalanced() const noexcept {
        for (std::uint32_t b = 0; b < k; ++b) {
            if (blockW[b] > nominalMaxW && blockCnt[b] > 1) return false;
        }
        return true;
    }

    inline bool isBoundary(std::uint32_t v) const noexcept {
        if (useDense) {
            const std::uint64_t ownBit = std::uint64_t{1} << part[v];
            for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
                if (edgeMask[hg.vEdges[ie]] != ownBit) return true;
            }
            return false;
        }
        for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
            if (sparsePins[hg.vEdges[ie]].size() > 1) return true;
        }
        return false;
    }

    inline bool canFit(std::uint32_t dst, std::uint64_t w) const noexcept {
        return blockW[dst] + w <= nominalMaxW || (blockCnt[dst] == 0 && w > nominalMaxW);
    }

    struct MoveEval {
        std::uint32_t dst = 0;
        std::int64_t gain = std::numeric_limits<std::int64_t>::min();
        std::uint64_t internalConn = 0;
    };

    MoveEval evalBestMove(std::uint32_t v, bool checkBalance, bool allowNonAdjacent) {
        const std::uint32_t src = part[v];
        const std::uint64_t wv = hg.vw[v];
        std::int64_t baseGain = 0;
        std::uint64_t intConn = 0;

        if (useDense) {
            std::uint64_t activeMask = 0;
            const std::uint64_t srcBit = std::uint64_t{1} << src;
            for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
                const std::uint32_t e = hg.vEdges[ie];
                const std::uint64_t we = hg.ew[e];
                if (pinCount[static_cast<std::size_t>(e) * k + src] == 1) {
                    baseGain += static_cast<std::int64_t>(we);
                } else {
                    intConn += we;
                }
                baseGain -= static_cast<std::int64_t>(we);
                std::uint64_t m = edgeMask[e] & ~srcBit;
                while (m) {
                    const std::uint32_t b = static_cast<std::uint32_t>(std::countr_zero(m));
                    m &= (m - 1);
                    if ((activeMask & (std::uint64_t{1} << b)) == 0) {
                        connBuf[b] = we;
                        activeMask |= (std::uint64_t{1} << b);
                    } else {
                        connBuf[b] += we;
                    }
                }
            }

            std::uint32_t bestDst = src;
            std::int64_t bestGain = std::numeric_limits<std::int64_t>::min();
            std::uint64_t bestLoad = std::numeric_limits<std::uint64_t>::max();

            for (std::uint64_t m = activeMask; m; m &= (m - 1)) {
                const std::uint32_t b = static_cast<std::uint32_t>(std::countr_zero(m));
                if (checkBalance && !canFit(b, wv)) continue;
                const std::int64_t g = baseGain + static_cast<std::int64_t>(connBuf[b]);
                const std::uint64_t loadAfter = blockW[b] + wv;
                if (g > bestGain || (g == bestGain && loadAfter < bestLoad)) {
                    bestGain = g;
                    bestDst = b;
                    bestLoad = loadAfter;
                }
            }
            if (allowNonAdjacent) {
                std::uint32_t lightB = src;
                std::uint64_t lightLoad = std::numeric_limits<std::uint64_t>::max();
                for (std::uint32_t b = 0; b < k; ++b) {
                    if (b == src || (activeMask & (std::uint64_t{1} << b))) continue;
                    if (checkBalance && !canFit(b, wv)) continue;
                    if (blockW[b] + wv < lightLoad) {
                        lightLoad = blockW[b] + wv;
                        lightB = b;
                    }
                }
                if (lightB != src &&
                    (baseGain > bestGain || (baseGain == bestGain && lightLoad < bestLoad))) {
                    bestGain = baseGain;
                    bestDst = lightB;
                }
            }
            return {bestDst, bestGain, intConn};
        }

        if (++gStamp == 0) {
            std::fill(connStamp.begin(), connStamp.end(), 0);
            gStamp = 1;
        }
        touchedBlocks.clear();
        for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
            const std::uint32_t e = hg.vEdges[ie];
            const std::uint64_t we = hg.ew[e];
            baseGain -= static_cast<std::int64_t>(we);
            for (const auto& [b, cnt] : sparsePins[e]) {
                if (b == src) {
                    if (cnt == 1) baseGain += static_cast<std::int64_t>(we);
                    else intConn += we;
                } else {
                    if (connStamp[b] != gStamp) {
                        connStamp[b] = gStamp;
                        connBuf[b] = we;
                        touchedBlocks.push_back(b);
                    } else {
                        connBuf[b] += we;
                    }
                }
            }
        }
        std::uint32_t bestDst = src;
        std::int64_t bestGain = std::numeric_limits<std::int64_t>::min();
        std::uint64_t bestLoad = std::numeric_limits<std::uint64_t>::max();
        for (std::uint32_t b : touchedBlocks) {
            if (checkBalance && !canFit(b, wv)) continue;
            const std::int64_t g = baseGain + static_cast<std::int64_t>(connBuf[b]);
            const std::uint64_t loadAfter = blockW[b] + wv;
            if (g > bestGain || (g == bestGain && loadAfter < bestLoad)) {
                bestGain = g;
                bestDst = b;
                bestLoad = loadAfter;
            }
        }
        if (allowNonAdjacent) {
            std::uint32_t lightB = src;
            std::uint64_t lightLoad = std::numeric_limits<std::uint64_t>::max();
            for (std::uint32_t b = 0; b < k; ++b) {
                if (b == src || connStamp[b] == gStamp) continue;
                if (checkBalance && !canFit(b, wv)) continue;
                if (blockW[b] + wv < lightLoad) {
                    lightLoad = blockW[b] + wv;
                    lightB = b;
                }
            }
            if (lightB != src &&
                (baseGain > bestGain || (baseGain == bestGain && lightLoad < bestLoad))) {
                bestGain = baseGain;
                bestDst = lightB;
            }
        }
        return {bestDst, bestGain, intConn};
    }

    inline std::pair<std::int64_t, std::uint64_t> evalSpecificMove(std::uint32_t v, std::uint32_t dst) const noexcept {
        const std::uint32_t src = part[v];
        if (src == dst) return {0, 0};
        std::int64_t g = 0;
        std::uint64_t intConn = 0;
        if (useDense) {
            for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
                const std::uint32_t e = hg.vEdges[ie];
                const std::size_t base = static_cast<std::size_t>(e) * k;
                const std::uint64_t we = hg.ew[e];
                if (pinCount[base + src] == 1) g += static_cast<std::int64_t>(we);
                else intConn += we;
                if (pinCount[base + dst] == 0) g -= static_cast<std::int64_t>(we);
            }
            return {g, intConn};
        }
        for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
            const std::uint32_t e = hg.vEdges[ie];
            const std::uint64_t we = hg.ew[e];
            std::uint32_t cSrc = 0, cDst = 0;
            for (const auto& [b, cnt] : sparsePins[e]) {
                if (b == src) cSrc = cnt;
                else if (b == dst) cDst = cnt;
            }
            if (cSrc == 1) g += static_cast<std::int64_t>(we);
            else intConn += we;
            if (cDst == 0) g -= static_cast<std::int64_t>(we);
        }
        return {g, intConn};
    }

    template <typename EdgeCb>
    std::int64_t applyMove(std::uint32_t v, std::uint32_t dst, EdgeCb&& onCriticalEdge) {
        const std::uint32_t src = part[v];
        if (src == dst) return 0;
        const std::uint64_t wv = hg.vw[v];
        part[v] = dst;
        blockW[src] -= wv;
        blockW[dst] += wv;
        --blockCnt[src];
        ++blockCnt[dst];

        std::int64_t gain = 0;
        if (useDense) {
            const std::uint64_t srcBit = std::uint64_t{1} << src;
            const std::uint64_t dstBit = std::uint64_t{1} << dst;
            for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
                const std::uint32_t e = hg.vEdges[ie];
                const std::size_t base = static_cast<std::size_t>(e) * k;
                const std::uint32_t newSrc = --pinCount[base + src];
                const std::uint32_t newDst = ++pinCount[base + dst];
                if (newSrc == 0) {
                    edgeMask[e] &= ~srcBit;
                    gain += static_cast<std::int64_t>(hg.ew[e]);
                }
                if (newDst == 1) {
                    edgeMask[e] |= dstBit;
                    gain -= static_cast<std::int64_t>(hg.ew[e]);
                }
                if (newSrc <= 1 || newDst <= 2) onCriticalEdge(e);
            }
        } else {
            for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
                const std::uint32_t e = hg.vEdges[ie];
                auto& sp = sparsePins[e];
                std::uint32_t newSrc = 0;
                std::uint32_t newDst = 0;
                for (std::size_t idx = 0; idx < sp.size(); ++idx) {
                    if (sp[idx].first == src) {
                        newSrc = --sp[idx].second;
                        if (newSrc == 0) {
                            sp[idx] = sp.back();
                            sp.pop_back();
                            gain += static_cast<std::int64_t>(hg.ew[e]);
                        }
                        break;
                    }
                }
                bool foundDst = false;
                for (auto& kv : sp) {
                    if (kv.first == dst) {
                        newDst = ++kv.second;
                        foundDst = true;
                        break;
                    }
                }
                if (!foundDst) {
                    sp.push_back({dst, 1});
                    newDst = 1;
                    gain -= static_cast<std::int64_t>(hg.ew[e]);
                }
                if (newSrc <= 1 || newDst <= 2) onCriticalEdge(e);
            }
        }
        curKm1 = static_cast<std::uint64_t>(static_cast<std::int64_t>(curKm1) - gain);
        return gain;
    }

    void repairBalance(SplitMix64& rng) {
        if (isBalanced()) return;
        std::vector<std::uint32_t> cands;
        struct CandMove {
            double score;
            std::int64_t gain;
            std::uint32_t v;
        };
        std::vector<CandMove> moves;

        for (int round = 0; round < 20 && !isBalanced(); ++round) {
            cands.clear();
            for (std::uint32_t v = 0; v < hg.nv; ++v) {
                const std::uint32_t b = part[v];
                if (blockW[b] > nominalMaxW && blockCnt[b] > 1) cands.push_back(v);
            }
            if (cands.empty()) break;
            deterministicShuffle(cands, rng);

            moves.clear();
            moves.reserve(cands.size());
            for (std::uint32_t v : cands) {
                const auto ev = evalBestMove(v, /*checkBalance=*/true, /*allowNonAdjacent=*/true);
                if (ev.dst == part[v]) continue;
                const std::uint64_t over = blockW[part[v]] - nominalMaxW;
                // Only defer huge vertices on early rounds when moving them HURTS cut!
                if (round < 6 && ev.gain < 0 && hg.vw[v] > over * 2 + 1024 && hg.vw[v] > nominalMaxW / 6) {
                    continue;
                }
                const double sc = (ev.gain >= 0)
                    ? (static_cast<double>(ev.gain) * static_cast<double>(hg.vw[v]) + 1.0)
                    : (static_cast<double>(ev.gain) / static_cast<double>(hg.vw[v]));
                moves.push_back({sc, ev.gain, v});
            }
            if (moves.empty()) {
                for (std::uint32_t v : cands) {
                    const auto ev = evalBestMove(v, /*checkBalance=*/true, /*allowNonAdjacent=*/true);
                    if (ev.dst != part[v]) {
                        moves.push_back({static_cast<double>(ev.gain) / static_cast<double>(hg.vw[v]), ev.gain, v});
                    }
                }
            }
            if (moves.empty()) {
                std::uint32_t heavyB = 0;
                for (std::uint32_t b = 1; b < k; ++b) {
                    if (blockCnt[b] > 1 && blockW[b] > blockW[heavyB]) heavyB = b;
                }
                std::uint32_t lightB = 0;
                for (std::uint32_t b = 1; b < k; ++b) {
                    if (blockW[b] < blockW[lightB]) lightB = b;
                }
                if (heavyB == lightB || blockW[heavyB] <= nominalMaxW) break;
                std::uint32_t pick = UINT32_MAX;
                for (std::uint32_t v : cands) {
                    if (part[v] == heavyB && (pick == UINT32_MAX || hg.vw[v] < hg.vw[pick])) pick = v;
                }
                if (pick == UINT32_MAX) break;
                applyMove(pick, lightB, [](std::uint32_t) {});
                continue;
            }

            std::sort(moves.begin(), moves.end(), [](const CandMove& a, const CandMove& b) {
                if (a.score != b.score) return a.score > b.score;
                if (a.gain != b.gain) return a.gain > b.gain;
                return a.v < b.v;
            });

            std::size_t moved = 0;
            for (const auto& cm : moves) {
                const std::uint32_t src = part[cm.v];
                if (blockW[src] <= nominalMaxW || blockCnt[src] <= 1) continue;
                const auto ev = evalBestMove(cm.v, /*checkBalance=*/true, /*allowNonAdjacent=*/true);
                if (ev.dst != src) {
                    applyMove(cm.v, ev.dst, [](std::uint32_t) {});
                    ++moved;
                }
            }
            if (moved == 0) break;
        }
    }

    void runLabelPropagation(int maxRounds, SplitMix64& rng) {
        if (hg.ne == 0 || hg.nv <= 1) return;
        std::vector<std::uint32_t> active;
        active.reserve(hg.nv);
        std::vector<std::uint32_t> inNext(hg.nv, 0);
        std::vector<std::uint32_t> nextActive;
        std::uint32_t nextStamp = 0;

        for (std::uint32_t v = 0; v < hg.nv; ++v) {
            if (isBoundary(v)) active.push_back(v);
        }

        constexpr std::uint32_t kMaxWakeEdge = 128;
        for (int round = 0; round < maxRounds && !active.empty(); ++round) {
            deterministicShuffle(active, rng);
            if (++nextStamp == 0) {
                std::fill(inNext.begin(), inNext.end(), 0);
                nextStamp = 1;
            }
            nextActive.clear();
            std::size_t moved = 0;
            const std::uint64_t km1Before = curKm1;

            for (std::uint32_t v : active) {
                if (!isBoundary(v)) continue;
                const std::uint32_t src = part[v];
                const auto ev = evalBestMove(v, /*checkBalance=*/true, /*allowNonAdjacent=*/false);
                if (ev.dst == src) continue;
                const bool accept =
                    (ev.gain > 0) ||
                    (ev.gain == 0 && (blockW[ev.dst] + hg.vw[v] < blockW[src]));
                if (!accept) continue;
                applyMove(v, ev.dst, [&](std::uint32_t e) {
                    const std::uint32_t b0 = hg.eOff[e], b1 = hg.eOff[e + 1];
                    if (b1 - b0 > kMaxWakeEdge) return;
                    for (std::uint32_t i = b0; i < b1; ++i) {
                        const std::uint32_t nb = hg.ePins[i];
                        if (inNext[nb] != nextStamp) {
                            inNext[nb] = nextStamp;
                            nextActive.push_back(nb);
                        }
                    }
                });
                ++moved;
            }
            active.swap(nextActive);
            if (moved == 0) break;
            if (round >= 1 && km1Before > 0 && (km1Before - curKm1) * 10000 < km1Before) break;
        }
    }

    // Active-boundary JET Deterministic Refinement:
    //   - Tracks boundary vertices incrementally (3x faster than scanning all nv!).
    //   - Only locks vertices that SURVIVED the afterburner filter.
    //   - Allows multi-hop cluster migration across 6-8 consecutive waves without
    //     greedy LP undoing exploration mid-wave!
    void runJetRefinement(int numDynamicRounds, int itersPerRound, SplitMix64& rng) {
        if (hg.ne == 0 || hg.nv <= 1) return;
        repairBalance(rng);

        std::vector<std::uint32_t> bestPart = part;
        std::uint64_t bestKm1 = curKm1;

        struct Proposed {
            std::int64_t gain;
            std::uint32_t v;
            std::uint32_t dst;
        };
        std::vector<Proposed> prop;
        prop.reserve(hg.nv / 4 + 64);
        std::vector<int> lockedIter(hg.nv, -1);

        std::vector<std::uint32_t> bnd;
        bnd.reserve(hg.nv / 2 + 64);
        std::vector<std::uint32_t> inBnd(hg.nv, 0);
        std::uint32_t bStamp = 0;

        auto refreshBoundary = [&]() {
            if (++bStamp == 0) {
                std::fill(inBnd.begin(), inBnd.end(), 0);
                bStamp = 1;
            }
            bnd.clear();
            for (std::uint32_t v = 0; v < hg.nv; ++v) {
                if (isBoundary(v)) {
                    inBnd[v] = bStamp;
                    bnd.push_back(v);
                }
            }
        };

        int globalIter = 0;
        for (int dr = 0; dr < numDynamicRounds; ++dr) {
            const double cBase = (dr == 0) ? 0.75 : (dr == 1 ? 0.30 : 0.08);
            const std::uint64_t roundStartBest = bestKm1;
            int staleIters = 0;
            refreshBoundary();

            for (int it = 0; it < itersPerRound; ++it, ++globalIter) {
                const double c = (it + 1 == itersPerRound)
                    ? 0.0
                    : cBase * (1.0 - 0.6 * static_cast<double>(it) / static_cast<double>(std::max(1, itersPerRound - 1)));
                prop.clear();

                for (std::uint32_t v : bnd) {
                    if (lockedIter[v] == globalIter) continue;
                    if (!isBoundary(v)) continue;
                    const auto ev = evalBestMove(v, /*checkBalance=*/false, /*allowNonAdjacent=*/false);
                    if (ev.dst == part[v]) continue;
                    const std::int64_t negAllow = -static_cast<std::int64_t>(
                        std::floor(c * static_cast<double>(ev.internalConn)));
                    if (ev.gain > 0 || (c > 0.0 && ev.gain >= negAllow)) {
                        prop.push_back({ev.gain, v, ev.dst});
                    }
                }
                if (prop.empty()) break;

                std::sort(prop.begin(), prop.end(), [](const Proposed& a, const Proposed& b) {
                    if (a.gain != b.gain) return a.gain > b.gain;
                    return a.v < b.v;
                });

                std::vector<std::pair<std::uint32_t, std::uint32_t>> movedLog;
                movedLog.reserve(prop.size());
                auto wakeBnd = [&](std::uint32_t e) {
                    const std::uint32_t b0 = hg.eOff[e], b1 = hg.eOff[e + 1];
                    if (b1 - b0 > 128) return;
                    for (std::uint32_t i = b0; i < b1; ++i) {
                        const std::uint32_t nb = hg.ePins[i];
                        if (inBnd[nb] != bStamp) {
                            inBnd[nb] = bStamp;
                            bnd.push_back(nb);
                        }
                    }
                };

                for (const auto& pm : prop) {
                    const std::uint32_t src = part[pm.v];
                    if (src == pm.dst) continue;
                    movedLog.push_back({pm.v, src});
                    applyMove(pm.v, pm.dst, wakeBnd);
                }

                // Afterburner: revert any move whose post-wave gain is strictly negative!
                // Lock ONLY vertices that survived the afterburner.
                for (std::size_t idx = movedLog.size(); idx-- > 0;) {
                    const auto [v, oldSrc] = movedLog[idx];
                    const auto [retGain, _] = evalSpecificMove(v, oldSrc);
                    if (retGain > 0) {
                        applyMove(v, oldSrc, [](std::uint32_t) {});
                    } else {
                        lockedIter[v] = globalIter + 1;
                    }
                }

                // Optimal rebalance; do NOT run greedy LP mid-wave on bold c > 0.15 so clusters
                // can complete multi-hop migrations across waves!
                repairBalance(rng);
                if (c <= 0.15) runLabelPropagation(1, rng);

                if (isBalanced() && curKm1 < bestKm1) {
                    const std::uint64_t gain = bestKm1 - curKm1;
                    const bool sig = (bestKm1 == 0) || (gain * 1000 >= bestKm1);
                    bestKm1 = curKm1;
                    bestPart = part;
                    staleIters = sig ? 0 : (staleIters + 1);
                } else {
                    ++staleIters;
                    if (staleIters >= 4) break;
                }
            }

            if (curKm1 != bestKm1 || !isBalanced()) {
                part = bestPart;
                rebuildState();
            }
            runLabelPropagation(2, rng);
            if (isBalanced() && curKm1 < bestKm1) {
                bestKm1 = curKm1;
                bestPart = part;
            }
            if (dr >= 1 && roundStartBest > 0 && (roundStartBest - bestKm1) * 1000 < roundStartBest) {
                break;
            }
        }
        if (curKm1 != bestKm1) {
            part = bestPart;
            rebuildState();
        }
    }

    // In-Place Pairwise 2-way FM on active cut block pairs (a, b)
    void runPairwiseFm(int maxRounds, SplitMix64& rng) {
        if (!useDense || k < 2 || hg.ne == 0 || hg.nv <= 2) return;
        const std::size_t maxPairsPerRound = (k <= 4) ? 6u : (k <= 8 ? 20u : 28u);

        struct HeapItem {
            std::int64_t gain;
            std::uint32_t seq;
            std::uint32_t v;
            bool operator<(const HeapItem& o) const noexcept {
                if (gain != o.gain) return gain < o.gain;
                return seq > o.seq;
            }
        };

        std::vector<std::uint32_t> locked(hg.nv, 0);
        std::vector<std::uint32_t> inBand(hg.nv, 0);
        std::vector<std::uint32_t> dirtyMark(hg.nv, 0);
        std::vector<std::uint32_t> dirtyList;
        dirtyList.reserve(256);
        std::vector<std::uint32_t> band;
        band.reserve(4096);
        std::vector<std::uint32_t> moveLog;
        moveLog.reserve(1024);

        std::uint32_t lStamp = 0, bStamp = 0, dStamp = 0;
        const std::size_t stallLimit = (hg.nv > 20000) ? 120u : 200u;
        const std::uint32_t maxWakeEdge = (hg.nv > 20000) ? 64u : 128u;
        const std::size_t maxMovesPerPair = (hg.nv > 20000) ? 2000u : 3500u;

        for (int round = 0; round < maxRounds; ++round) {
            std::vector<std::uint64_t> pairCut(static_cast<std::size_t>(k) * k, 0);
            for (std::uint32_t e = 0; e < hg.ne; ++e) {
                const std::uint64_t m = edgeMask[e];
                if (std::popcount(m) < 2) continue;
                const std::uint64_t we = hg.ew[e];
                for (std::uint64_t m1 = m; m1; m1 &= (m1 - 1)) {
                    const std::uint32_t a = static_cast<std::uint32_t>(std::countr_zero(m1));
                    for (std::uint64_t m2 = m1 & (m1 - 1); m2; m2 &= (m2 - 1)) {
                        const std::uint32_t b = static_cast<std::uint32_t>(std::countr_zero(m2));
                        pairCut[static_cast<std::size_t>(a) * k + b] += we;
                    }
                }
            }

            struct BlockPair {
                std::uint64_t cutW;
                std::uint32_t a;
                std::uint32_t b;
            };
            std::vector<BlockPair> pairs;
            for (std::uint32_t a = 0; a < k; ++a) {
                for (std::uint32_t b = a + 1; b < k; ++b) {
                    const std::uint64_t w = pairCut[static_cast<std::size_t>(a) * k + b];
                    if (w > 0) pairs.push_back({w, a, b});
                }
            }
            std::sort(pairs.begin(), pairs.end(), [](const BlockPair& x, const BlockPair& y) {
                if (x.cutW != y.cutW) return x.cutW > y.cutW;
                return std::tie(x.a, x.b) < std::tie(y.a, y.b);
            });
            if (pairs.size() > maxPairsPerRound) pairs.resize(maxPairsPerRound);

            const std::uint64_t roundStartKm1 = curKm1;
            for (const auto& pr : pairs) {
                const std::uint32_t a = pr.a;
                const std::uint32_t b = pr.b;
                const std::uint64_t abMask = (std::uint64_t{1} << a) | (std::uint64_t{1} << b);

                if (++bStamp == 0) {
                    std::fill(inBand.begin(), inBand.end(), 0);
                    bStamp = 1;
                }
                band.clear();
                for (std::uint32_t e = 0; e < hg.ne; ++e) {
                    if ((edgeMask[e] & abMask) != abMask) continue;
                    const std::uint32_t b0 = hg.eOff[e], b1 = hg.eOff[e + 1];
                    for (std::uint32_t i = b0; i < b1; ++i) {
                        const std::uint32_t v = hg.ePins[i];
                        if ((part[v] == a || part[v] == b) && inBand[v] != bStamp) {
                            inBand[v] = bStamp;
                            band.push_back(v);
                        }
                    }
                }
                if (band.empty()) continue;
                deterministicShuffle(band, rng);

                if (++lStamp == 0) {
                    std::fill(locked.begin(), locked.end(), 0);
                    lStamp = 1;
                }
                std::priority_queue<HeapItem> pq;
                std::uint32_t seq = 0;
                for (std::uint32_t v : band) {
                    const std::uint32_t dst = (part[v] == a) ? b : a;
                    const auto [g, _] = evalSpecificMove(v, dst);
                    pq.push({g, seq++, v});
                }

                moveLog.clear();
                std::uint64_t bestKm1 = curKm1;
                std::size_t bestStep = 0;
                std::size_t fruitless = 0;

                while (!pq.empty() && fruitless < stallLimit && moveLog.size() < maxMovesPerPair) {
                    const HeapItem top = pq.top();
                    pq.pop();
                    if (locked[top.v] == lStamp) continue;
                    const std::uint32_t src = part[top.v];
                    if (src != a && src != b) continue;
                    const std::uint32_t dst = (src == a) ? b : a;
                    if (!canFit(dst, hg.vw[top.v]) || blockCnt[src] <= 1) continue;

                    const auto [cg, _] = evalSpecificMove(top.v, dst);
                    if (cg < top.gain) {
                        pq.push({cg, seq++, top.v});
                        continue;
                    }

                    locked[top.v] = lStamp;
                    moveLog.push_back(top.v);

                    if (++dStamp == 0) {
                        std::fill(dirtyMark.begin(), dirtyMark.end(), 0);
                        dStamp = 1;
                    }
                    dirtyList.clear();
                    applyMove(top.v, dst, [&](std::uint32_t e) {
                        const std::uint32_t b0 = hg.eOff[e], b1 = hg.eOff[e + 1];
                        if (b1 - b0 > maxWakeEdge) return;
                        for (std::uint32_t i = b0; i < b1; ++i) {
                            const std::uint32_t nb = hg.ePins[i];
                            if ((part[nb] == a || part[nb] == b) &&
                                locked[nb] != lStamp && dirtyMark[nb] != dStamp) {
                                dirtyMark[nb] = dStamp;
                                dirtyList.push_back(nb);
                            }
                        }
                    });
                    for (std::uint32_t nb : dirtyList) {
                        const std::uint32_t nbDst = (part[nb] == a) ? b : a;
                        const auto [ng, _] = evalSpecificMove(nb, nbDst);
                        pq.push({ng, seq++, nb});
                    }

                    if (curKm1 < bestKm1) {
                        bestKm1 = curKm1;
                        bestStep = moveLog.size();
                        fruitless = 0;
                    } else {
                        ++fruitless;
                    }
                }

                for (std::size_t i = moveLog.size(); i > bestStep; --i) {
                    const std::uint32_t v = moveLog[i - 1];
                    const std::uint32_t orig = (part[v] == a) ? b : a;
                    applyMove(v, orig, [](std::uint32_t) {});
                }
            }

            if (curKm1 >= roundStartKm1 ||
                (roundStartKm1 > 0 && (roundStartKm1 - curKm1) * 5000 < roundStartKm1)) {
                break;
            }
        }
    }

    void runCoarseKWayFm(int maxPasses, std::size_t stallLimit, SplitMix64& rng) {
        if (hg.ne == 0 || hg.nv <= 1 || hg.nv > 6000) return;

        struct HeapItem {
            std::int64_t gain;
            std::uint32_t seq;
            std::uint32_t v;
            bool operator<(const HeapItem& o) const noexcept {
                if (gain != o.gain) return gain < o.gain;
                return seq > o.seq;
            }
        };
        struct MoveRec {
            std::uint32_t v;
            std::uint32_t src;
        };

        std::vector<std::uint32_t> locked(hg.nv, 0);
        std::vector<std::uint32_t> dirtyMark(hg.nv, 0);
        std::vector<std::uint32_t> dirtyList;
        std::vector<std::uint32_t> bnd;
        std::vector<MoveRec> moveLog;
        std::uint32_t lStamp = 0, dStamp = 0;

        for (int pass = 0; pass < maxPasses; ++pass) {
            if (++lStamp == 0) {
                std::fill(locked.begin(), locked.end(), 0);
                lStamp = 1;
            }
            bnd.clear();
            for (std::uint32_t v = 0; v < hg.nv; ++v) {
                if (isBoundary(v)) bnd.push_back(v);
            }
            if (bnd.empty()) break;
            deterministicShuffle(bnd, rng);

            std::priority_queue<HeapItem> pq;
            std::uint32_t seq = 0;
            for (std::uint32_t v : bnd) {
                const auto ev = evalBestMove(v, /*checkBalance=*/true, /*allowNonAdjacent=*/false);
                if (ev.dst != part[v]) pq.push({ev.gain, seq++, v});
            }

            moveLog.clear();
            std::uint64_t bestKm1 = curKm1;
            std::size_t bestStep = 0;
            std::size_t fruitless = 0;

            while (!pq.empty() && fruitless < stallLimit) {
                const HeapItem top = pq.top();
                pq.pop();
                if (locked[top.v] == lStamp) continue;
                const auto ev = evalBestMove(top.v, /*checkBalance=*/true, /*allowNonAdjacent=*/false);
                if (ev.dst == part[top.v]) continue;
                if (ev.gain < top.gain) {
                    pq.push({ev.gain, seq++, top.v});
                    continue;
                }
                const std::uint32_t src = part[top.v];
                locked[top.v] = lStamp;
                moveLog.push_back({top.v, src});

                if (++dStamp == 0) {
                    std::fill(dirtyMark.begin(), dirtyMark.end(), 0);
                    dStamp = 1;
                }
                dirtyList.clear();
                applyMove(top.v, ev.dst, [&](std::uint32_t e) {
                    const std::uint32_t b0 = hg.eOff[e], b1 = hg.eOff[e + 1];
                    if (b1 - b0 > 128) return;
                    for (std::uint32_t i = b0; i < b1; ++i) {
                        const std::uint32_t nb = hg.ePins[i];
                        if (locked[nb] != lStamp && dirtyMark[nb] != dStamp) {
                            dirtyMark[nb] = dStamp;
                            dirtyList.push_back(nb);
                        }
                    }
                });
                for (std::uint32_t nb : dirtyList) {
                    const auto nev = evalBestMove(nb, /*checkBalance=*/true, /*allowNonAdjacent=*/false);
                    if (nev.dst != part[nb]) pq.push({nev.gain, seq++, nb});
                }

                if (curKm1 < bestKm1) {
                    bestKm1 = curKm1;
                    bestStep = moveLog.size();
                    fruitless = 0;
                } else {
                    ++fruitless;
                }
            }

            for (std::size_t i = moveLog.size(); i > bestStep; --i) {
                applyMove(moveLog[i - 1].v, moveLog[i - 1].src, [](std::uint32_t) {});
            }
            if (bestStep == 0) break;
        }
    }
};

// ============================================================================
// Multilevel Recursive Bisection & Direct k-way GHG (Coarsest-Level IP)
// ============================================================================
inline std::uint32_t findPeripheralSeed(const CompactHg& hg,
                                        const std::vector<std::uint8_t>* allowed,
                                        SplitMix64& rng) {
    std::vector<std::uint32_t> pool;
    pool.reserve(hg.nv);
    for (std::uint32_t v = 0; v < hg.nv; ++v) {
        if (!allowed || (*allowed)[v]) pool.push_back(v);
    }
    if (pool.empty()) return 0;
    std::uint32_t cur = pool[rng.nextBounded(pool.size())];

    std::vector<std::uint32_t> vis(hg.nv, 0);
    std::vector<std::uint32_t> q;
    q.reserve(pool.size());
    std::uint32_t stamp = 0;

    for (int bfs = 0; bfs < 2; ++bfs) {
        ++stamp;
        q.clear();
        q.push_back(cur);
        vis[cur] = stamp;
        std::size_t head = 0;
        while (head < q.size()) {
            const std::uint32_t u = q[head++];
            for (std::uint32_t ie = hg.vOff[u]; ie < hg.vOff[u + 1]; ++ie) {
                const std::uint32_t e = hg.vEdges[ie];
                const std::uint32_t b0 = hg.eOff[e], b1 = hg.eOff[e + 1];
                if (b1 - b0 > 256) continue;
                for (std::uint32_t i = b0; i < b1; ++i) {
                    const std::uint32_t nb = hg.ePins[i];
                    if (vis[nb] != stamp && (!allowed || (*allowed)[nb])) {
                        vis[nb] = stamp;
                        q.push_back(nb);
                    }
                }
            }
        }
        cur = q.back();
    }
    return cur;
}

inline std::vector<std::uint32_t> growBisection(const CompactHg& hg,
                                                std::uint64_t target0,
                                                std::uint64_t cap0,
                                                SplitMix64& rng) {
    const std::uint32_t n = hg.nv;
    std::vector<std::uint32_t> part(n, 1);
    if (n == 0) return part;

    std::vector<std::uint32_t> pin0(hg.ne, 0);
    std::vector<std::uint32_t> pin1(hg.ne, 0);
    std::vector<std::int64_t> gain(n, 0);
    for (std::uint32_t e = 0; e < hg.ne; ++e) {
        const std::uint32_t sz = hg.eOff[e + 1] - hg.eOff[e];
        pin1[e] = sz;
        const std::int64_t w = static_cast<std::int64_t>(hg.ew[e]);
        for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
            gain[hg.ePins[i]] -= w;
        }
    }

    struct Item {
        std::int64_t g;
        std::uint32_t seq;
        std::uint32_t v;
        bool operator<(const Item& o) const noexcept {
            if (g != o.g) return g < o.g;
            return seq > o.seq;
        }
    };
    std::priority_queue<Item> pq;
    std::uint32_t seq = 0;

    auto addTo0 = [&](std::uint32_t u, std::uint64_t& w0) {
        part[u] = 0;
        w0 += hg.vw[u];
        for (std::uint32_t ie = hg.vOff[u]; ie < hg.vOff[u + 1]; ++ie) {
            const std::uint32_t e = hg.vEdges[ie];
            const std::uint32_t old0 = pin0[e]++;
            const std::uint32_t new1 = --pin1[e];
            const std::int64_t w = static_cast<std::int64_t>(hg.ew[e]);
            const std::uint32_t b0 = hg.eOff[e], b1 = hg.eOff[e + 1];
            if (old0 == 0) {
                for (std::uint32_t i = b0; i < b1; ++i) {
                    const std::uint32_t v = hg.ePins[i];
                    if (part[v] == 1) {
                        gain[v] += w;
                        pq.push({gain[v], seq++, v});
                    }
                }
            }
            if (new1 == 1) {
                for (std::uint32_t i = b0; i < b1; ++i) {
                    const std::uint32_t v = hg.ePins[i];
                    if (part[v] == 1) {
                        gain[v] += w;
                        pq.push({gain[v], seq++, v});
                    }
                }
            }
        }
    };

    std::uint64_t w0 = 0;
    const std::uint32_t seed0 = findPeripheralSeed(hg, nullptr, rng);
    addTo0(seed0, w0);

    std::vector<std::uint32_t> fallbackOrder(n);
    std::iota(fallbackOrder.begin(), fallbackOrder.end(), 0);
    deterministicShuffle(fallbackOrder, rng);
    std::size_t fbIdx = 0;

    while (w0 < target0) {
        std::uint32_t chosen = UINT32_MAX;
        while (!pq.empty()) {
            const Item it = pq.top();
            pq.pop();
            if (part[it.v] != 1 || it.g != gain[it.v]) continue;
            if (w0 + hg.vw[it.v] <= cap0) {
                chosen = it.v;
                break;
            }
        }
        if (chosen == UINT32_MAX) {
            while (fbIdx < n && (part[fallbackOrder[fbIdx]] != 1 || w0 + hg.vw[fallbackOrder[fbIdx]] > cap0)) {
                ++fbIdx;
            }
            if (fbIdx >= n) break;
            chosen = fallbackOrder[fbIdx++];
        }
        addTo0(chosen, w0);
    }
    return part;
}

inline std::uint64_t refineBisectionFm(const CompactHg& hg,
                                       std::vector<std::uint32_t>& part,
                                       std::uint64_t cap0,
                                       std::uint64_t cap1,
                                       SplitMix64& rng) {
    const std::uint32_t n = hg.nv;
    std::array<std::uint64_t, 2> bw{0, 0};
    std::array<std::uint32_t, 2> bc{0, 0};
    for (std::uint32_t v = 0; v < n; ++v) {
        bw[part[v]] += hg.vw[v];
        ++bc[part[v]];
    }
    const std::array<std::uint64_t, 2> cap{cap0, cap1};

    std::vector<std::uint32_t> pin0(hg.ne, 0), pin1(hg.ne, 0);
    std::uint64_t curCut = 0;
    for (std::uint32_t e = 0; e < hg.ne; ++e) {
        for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
            if (part[hg.ePins[i]] == 0) ++pin0[e];
            else ++pin1[e];
        }
        if (pin0[e] > 0 && pin1[e] > 0) curCut += hg.ew[e];
    }

    auto calcGain = [&](std::uint32_t v) -> std::int64_t {
        const std::uint32_t src = part[v];
        std::int64_t g = 0;
        for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
            const std::uint32_t e = hg.vEdges[ie];
            const std::uint32_t pSrc = (src == 0) ? pin0[e] : pin1[e];
            const std::uint32_t pDst = (src == 0) ? pin1[e] : pin0[e];
            if (pSrc == 1) g += static_cast<std::int64_t>(hg.ew[e]);
            if (pDst == 0) g -= static_cast<std::int64_t>(hg.ew[e]);
        }
        return g;
    };

    auto move2 = [&](std::uint32_t v, auto&& onEdge) {
        const std::uint32_t src = part[v];
        const std::uint32_t dst = 1u - src;
        part[v] = dst;
        bw[src] -= hg.vw[v];
        bw[dst] += hg.vw[v];
        --bc[src];
        ++bc[dst];
        std::int64_t g = 0;
        for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
            const std::uint32_t e = hg.vEdges[ie];
            std::uint32_t& pSrc = (src == 0) ? pin0[e] : pin1[e];
            std::uint32_t& pDst = (src == 0) ? pin1[e] : pin0[e];
            --pSrc;
            ++pDst;
            if (pSrc == 0) g += static_cast<std::int64_t>(hg.ew[e]);
            if (pDst == 1) g -= static_cast<std::int64_t>(hg.ew[e]);
            if (pSrc <= 1 || pDst <= 2) onEdge(e);
        }
        curCut = static_cast<std::uint64_t>(static_cast<std::int64_t>(curCut) - g);
    };

    for (int r = 0; r < 24; ++r) {
        std::uint32_t ov = UINT32_MAX;
        if (bw[0] > cap[0] && bc[0] > 1) ov = 0;
        else if (bw[1] > cap[1] && bc[1] > 1) ov = 1;
        if (ov == UINT32_MAX) break;
        const std::uint32_t dst = 1u - ov;
        std::uint32_t bestV = UINT32_MAX;
        double bestRatio = -1e300;
        for (std::uint32_t v = 0; v < n; ++v) {
            if (part[v] != ov) continue;
            if (bw[dst] + hg.vw[v] > cap[dst] && bc[dst] > 0) continue;
            const double rat = static_cast<double>(calcGain(v)) / static_cast<double>(hg.vw[v]);
            if (bestV == UINT32_MAX || rat > bestRatio) {
                bestRatio = rat;
                bestV = v;
            }
        }
        if (bestV == UINT32_MAX) {
            for (std::uint32_t v = 0; v < n; ++v) {
                if (part[v] == ov && (bestV == UINT32_MAX || hg.vw[v] < hg.vw[bestV])) bestV = v;
            }
        }
        if (bestV == UINT32_MAX) break;
        move2(bestV, [](std::uint32_t) {});
    }

    struct Item {
        std::int64_t g;
        std::uint32_t seq;
        std::uint32_t v;
        bool operator<(const Item& o) const noexcept {
            if (g != o.g) return g < o.g;
            return seq > o.seq;
        }
    };
    std::vector<std::uint32_t> locked(n, 0);
    std::uint32_t lStamp = 0;
    std::vector<std::uint32_t> moveLog;
    moveLog.reserve(n);
    std::vector<std::uint32_t> order(n);
    std::iota(order.begin(), order.end(), 0);
    const std::size_t stallLimit = std::max<std::size_t>(48, std::min<std::size_t>(200, n / 2));

    for (int pass = 0; pass < 6; ++pass) {
        if (++lStamp == 0) {
            std::fill(locked.begin(), locked.end(), 0);
            lStamp = 1;
        }
        deterministicShuffle(order, rng);
        std::priority_queue<Item> pq;
        std::uint32_t seq = 0;
        for (std::uint32_t v : order) pq.push({calcGain(v), seq++, v});

        moveLog.clear();
        std::uint64_t bestCut = curCut;
        std::size_t bestStep = 0;
        std::size_t fruitless = 0;

        while (!pq.empty() && fruitless < stallLimit) {
            const Item top = pq.top();
            pq.pop();
            if (locked[top.v] == lStamp) continue;
            const std::uint32_t src = part[top.v];
            const std::uint32_t dst = 1u - src;
            if (bw[dst] + hg.vw[top.v] > cap[dst] || bc[src] <= 1) continue;
            const std::int64_t cg = calcGain(top.v);
            if (cg < top.g) {
                pq.push({cg, seq++, top.v});
                continue;
            }
            locked[top.v] = lStamp;
            moveLog.push_back(top.v);
            move2(top.v, [&](std::uint32_t e) {
                for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
                    const std::uint32_t nb = hg.ePins[i];
                    if (locked[nb] != lStamp) pq.push({calcGain(nb), seq++, nb});
                }
            });
            if (curCut < bestCut) {
                bestCut = curCut;
                bestStep = moveLog.size();
                fruitless = 0;
            } else {
                ++fruitless;
            }
        }
        for (std::size_t i = moveLog.size(); i > bestStep; --i) {
            move2(moveLog[i - 1], [](std::uint32_t) {});
        }
        if (bestStep == 0) break;
    }
    return curCut;
}

inline std::vector<std::uint32_t> bisectMultilevel(const CompactHg& hg,
                                                   std::uint64_t ideal0,
                                                   std::uint64_t cap0,
                                                   std::uint64_t cap1,
                                                   SplitMix64& rng) {
    const std::uint64_t minCap = std::min(cap0, cap1);
    const std::uint64_t maxClusterW = std::max<std::uint64_t>(1, minCap / 16);
    const std::uint64_t heavyCap = std::max<std::uint64_t>(maxClusterW, minCap / 2);

    std::vector<CompactHg> lvls;
    std::vector<std::vector<std::uint32_t>> maps;
    const CompactHg* cur = &hg;
    for (int d = 0; d < 14 && cur->nv > 40; ++d) {
        CompactHg nxt;
        std::vector<std::uint32_t> mp;
        if (!coarsenOneLevel(*cur, maxClusterW, heavyCap, nullptr, nullptr, rng, 1, nxt, mp, nullptr, nullptr))
            break;
        maps.push_back(std::move(mp));
        lvls.push_back(std::move(nxt));
        cur = &lvls.back();
    }

    std::vector<std::uint32_t> bestPart;
    std::uint64_t bestCut = UINT64_MAX;
    bool bestFeas = false;
    for (int s = 0; s < 4; ++s) {
        auto bi = growBisection(*cur, ideal0, cap0, rng);
        const std::uint64_t cut = refineBisectionFm(*cur, bi, cap0, cap1, rng);
        std::uint64_t w0 = 0, w1 = 0;
        for (std::uint32_t v = 0; v < cur->nv; ++v) {
            if (bi[v] == 0) w0 += cur->vw[v];
            else w1 += cur->vw[v];
        }
        const bool feas = (w0 <= cap0 && w1 <= cap1);
        if (bestPart.empty() || (feas && !bestFeas) || (feas == bestFeas && cut < bestCut)) {
            bestPart = std::move(bi);
            bestCut = cut;
            bestFeas = feas;
        }
    }

    for (std::size_t idx = lvls.size(); idx-- > 0;) {
        const CompactHg& lHg = (idx == 0) ? hg : lvls[idx - 1];
        const auto& mp = maps[idx];
        std::vector<std::uint32_t> proj(lHg.nv);
        for (std::uint32_t v = 0; v < lHg.nv; ++v) proj[v] = bestPart[mp[v]];
        refineBisectionFm(lHg, proj, cap0, cap1, rng);
        bestPart = std::move(proj);
    }
    return bestPart;
}

inline CompactHg extractSubHg(const CompactHg& hg,
                              const std::vector<std::uint32_t>& part,
                              std::uint32_t targetBlock,
                              std::vector<std::uint32_t>& localToGlobal) {
    localToGlobal.clear();
    std::vector<std::uint32_t> globalToLocal(hg.nv, UINT32_MAX);
    CompactHg sub;
    for (std::uint32_t v = 0; v < hg.nv; ++v) {
        if (part[v] == targetBlock) {
            globalToLocal[v] = static_cast<std::uint32_t>(localToGlobal.size());
            localToGlobal.push_back(v);
            sub.vw.push_back(hg.vw[v]);
            sub.totalW += hg.vw[v];
        }
    }
    sub.nv = static_cast<std::uint32_t>(localToGlobal.size());
    sub.eOff.push_back(0);
    EdgeDedupTable dedup(hg.ne);
    std::vector<std::uint32_t> tmp;
    for (std::uint32_t e = 0; e < hg.ne; ++e) {
        tmp.clear();
        for (std::uint32_t i = hg.eOff[e]; i < hg.eOff[e + 1]; ++i) {
            const std::uint32_t lv = globalToLocal[hg.ePins[i]];
            if (lv != UINT32_MAX) tmp.push_back(lv);
        }
        if (tmp.size() >= 2) {
            std::sort(tmp.begin(), tmp.end());
            tmp.erase(std::unique(tmp.begin(), tmp.end()), tmp.end());
            if (tmp.size() >= 2) dedup.insertOrMerge(tmp, hg.ew[e], sub);
        }
    }
    sub.ne = static_cast<std::uint32_t>(sub.ew.size());
    buildVertexCsr(sub);
    return sub;
}

inline std::vector<std::uint32_t> recursiveBisection(const CompactHg& hg,
                                                     std::uint32_t k,
                                                     std::uint64_t globalMaxBlockW,
                                                     SplitMix64& rng) {
    std::vector<std::uint32_t> res(hg.nv, 0);
    if (k <= 1 || hg.nv == 0) return res;
    if (hg.nv <= k) {
        std::vector<std::uint32_t> order(hg.nv);
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
            return hg.vw[a] > hg.vw[b];
        });
        for (std::uint32_t i = 0; i < hg.nv; ++i) res[order[i]] = i % k;
        return res;
    }

    const std::uint32_t kL = k / 2;
    const std::uint32_t kR = k - kL;
    const std::uint64_t hardMaxL = static_cast<std::uint64_t>(kL) * globalMaxBlockW;
    const std::uint64_t hardMaxR = static_cast<std::uint64_t>(kR) * globalMaxBlockW;

    const double steps = std::max(1.0, std::ceil(std::log2(static_cast<double>(k))));
    const double ratio = (hg.totalW > 0)
        ? (static_cast<double>(globalMaxBlockW) * static_cast<double>(k) / static_cast<double>(hg.totalW))
        : 1.0;
    const double epsStep = ratio > 1.0 ? (std::pow(ratio, 1.0 / steps) - 1.0) : 0.0;
    const std::uint64_t idealL = static_cast<std::uint64_t>(
        std::llround(static_cast<double>(hg.totalW) * static_cast<double>(kL) / static_cast<double>(k)));
    const std::uint64_t idealR = hg.totalW - idealL;
    std::uint64_t capL = std::min<std::uint64_t>(
        hardMaxL, static_cast<std::uint64_t>(std::floor((1.0 + epsStep) * static_cast<double>(idealL) + 1e-9)));
    std::uint64_t capR = std::min<std::uint64_t>(
        hardMaxR, static_cast<std::uint64_t>(std::floor((1.0 + epsStep) * static_cast<double>(idealR) + 1e-9)));
    capL = std::max(capL, idealL);
    capR = std::max(capR, idealR);
    if (capL + capR < hg.totalW) {
        capL = std::max(capL, hardMaxL);
        capR = std::max(capR, hardMaxR);
    }

    auto bestBi = bisectMultilevel(hg, idealL, capL, capR, rng);

    std::vector<std::uint32_t> mapL, mapR;
    const CompactHg hgL = extractSubHg(hg, bestBi, 0, mapL);
    const CompactHg hgR = extractSubHg(hg, bestBi, 1, mapR);
    const auto partL = recursiveBisection(hgL, kL, globalMaxBlockW, rng);
    const auto partR = recursiveBisection(hgR, kR, globalMaxBlockW, rng);
    for (std::size_t i = 0; i < mapL.size(); ++i) res[mapL[i]] = partL[i];
    for (std::size_t i = 0; i < mapR.size(); ++i) res[mapR[i]] = kL + partR[i];
    return res;
}

inline std::vector<std::uint32_t> directKWayGhg(const CompactHg& hg,
                                                std::uint32_t k,
                                                std::uint64_t maxBlockW,
                                                SplitMix64& rng) {
    const std::uint32_t n = hg.nv;
    std::vector<std::uint32_t> part(n, k - 1);
    std::vector<std::uint8_t> unassigned(n, 1);
    std::uint64_t remW = hg.totalW;

    std::vector<std::uint32_t> pinInCur(hg.ne, 0);
    std::vector<std::uint32_t> pinUnassigned(hg.ne, 0);
    for (std::uint32_t e = 0; e < hg.ne; ++e) pinUnassigned[e] = hg.eOff[e + 1] - hg.eOff[e];

    std::vector<std::int64_t> gain(n, 0);
    std::vector<std::uint32_t> order(n);
    std::iota(order.begin(), order.end(), 0);

    for (std::uint32_t b = 0; b + 1 < k; ++b) {
        const std::uint32_t remBlocks = k - b;
        const std::uint64_t targetW = remW / remBlocks;
        const std::uint64_t cap = std::max(targetW, maxBlockW);

        std::fill(pinInCur.begin(), pinInCur.end(), 0);
        for (std::uint32_t v = 0; v < n; ++v) {
            if (!unassigned[v]) continue;
            std::int64_t g = 0;
            for (std::uint32_t ie = hg.vOff[v]; ie < hg.vOff[v + 1]; ++ie) {
                const std::uint32_t e = hg.vEdges[ie];
                if (pinUnassigned[e] > 1) g -= static_cast<std::int64_t>(hg.ew[e]);
            }
            gain[v] = g;
        }

        struct Item {
            std::int64_t g;
            std::uint32_t seq;
            std::uint32_t v;
            bool operator<(const Item& o) const noexcept {
                if (g != o.g) return g < o.g;
                return seq > o.seq;
            }
        };
        std::priority_queue<Item> pq;
        std::uint32_t seq = 0;

        auto addToBlock = [&](std::uint32_t u, std::uint64_t& curW) {
            unassigned[u] = 0;
            part[u] = b;
            curW += hg.vw[u];
            remW -= hg.vw[u];
            for (std::uint32_t ie = hg.vOff[u]; ie < hg.vOff[u + 1]; ++ie) {
                const std::uint32_t e = hg.vEdges[ie];
                const std::uint32_t oldCur = pinInCur[e]++;
                const std::uint32_t newUn = --pinUnassigned[e];
                const std::int64_t w = static_cast<std::int64_t>(hg.ew[e]);
                const std::uint32_t b0 = hg.eOff[e], b1 = hg.eOff[e + 1];
                if (oldCur == 0) {
                    for (std::uint32_t i = b0; i < b1; ++i) {
                        const std::uint32_t v = hg.ePins[i];
                        if (unassigned[v]) {
                            gain[v] += w;
                            pq.push({gain[v], seq++, v});
                        }
                    }
                }
                if (newUn == 1) {
                    for (std::uint32_t i = b0; i < b1; ++i) {
                        const std::uint32_t v = hg.ePins[i];
                        if (unassigned[v]) {
                            gain[v] += w;
                            pq.push({gain[v], seq++, v});
                        }
                    }
                }
            }
        };

        std::uint64_t curW = 0;
        const std::uint32_t seedV = findPeripheralSeed(hg, &unassigned, rng);
        if (unassigned[seedV]) addToBlock(seedV, curW);

        deterministicShuffle(order, rng);
        std::size_t fbIdx = 0;
        while (curW < targetW) {
            std::uint32_t chosen = UINT32_MAX;
            while (!pq.empty()) {
                const Item it = pq.top();
                pq.pop();
                if (!unassigned[it.v] || it.g != gain[it.v]) continue;
                if (curW + hg.vw[it.v] <= cap) {
                    chosen = it.v;
                    break;
                }
            }
            if (chosen == UINT32_MAX) {
                while (fbIdx < n && (!unassigned[order[fbIdx]] || curW + hg.vw[order[fbIdx]] > cap)) {
                    ++fbIdx;
                }
                if (fbIdx >= n) break;
                chosen = order[fbIdx++];
            }
            addToBlock(chosen, curW);
        }
    }
    return part;
}

inline std::vector<std::uint32_t> partitionCoarsest(const CompactHg& hg,
                                                    std::uint32_t k,
                                                    std::uint64_t maxBlockW,
                                                    std::uint64_t baseSeed,
                                                    std::size_t solverThreads) {
    constexpr std::size_t kNumRbStarts = 20;
    constexpr std::size_t kNumGhgStarts = 4;
    constexpr std::size_t kTotalStarts = kNumRbStarts + kNumGhgStarts;

    struct CandResult {
        std::vector<std::uint32_t> part;
        std::uint64_t km1 = UINT64_MAX;
        std::uint64_t maxW = UINT64_MAX;
        bool feasible = false;
    };
    std::vector<CandResult> results(kTotalStarts);

    auto evalOne = [&](std::size_t idx) {
        SplitMix64 rng(baseSeed ^ (0x243f6a8885a308d3ULL * (idx + 1)));
        std::vector<std::uint32_t> p = (idx < kNumRbStarts)
            ? recursiveBisection(hg, k, maxBlockW, rng)
            : directKWayGhg(hg, k, maxBlockW, rng);
        KWayRefiner ref(hg, k, maxBlockW, std::move(p));
        ref.repairBalance(rng);
        ref.runLabelPropagation(5, rng);
        ref.runPairwiseFm(2, rng);
        ref.runCoarseKWayFm(3, 180, rng);
        ref.repairBalance(rng);

        CandResult r;
        r.km1 = ref.curKm1;
        r.maxW = *std::max_element(ref.blockW.begin(), ref.blockW.end());
        r.feasible = ref.isBalanced();
        r.part = std::move(ref.part);
        results[idx] = std::move(r);
    };

    const std::size_t nThreads = std::min<std::size_t>(
        std::max<std::size_t>(1, solverThreads),
        hg.nv >= 48 ? kTotalStarts : 1);
    runParallelBounded(nThreads, kTotalStarts, evalOne);

    // Deep-polish the top 4 candidates with full JET + PairwiseFM + k-way FM!
    std::vector<std::size_t> rank(kTotalStarts);
    std::iota(rank.begin(), rank.end(), 0);
    std::stable_sort(rank.begin(), rank.end(), [&](std::size_t ia, std::size_t ib) {
        const auto& a = results[ia];
        const auto& b = results[ib];
        if (a.feasible != b.feasible) return a.feasible > b.feasible;
        if (a.km1 != b.km1) return a.km1 < b.km1;
        return a.maxW < b.maxW;
    });

    const std::size_t topK = std::min<std::size_t>(4, kTotalStarts);
    auto deepPolish = [&](std::size_t rIdx) {
        const std::size_t idx = rank[rIdx];
        SplitMix64 rng(baseSeed ^ (0x9e3779b97f4a7c15ULL * (idx + 31)));
        KWayRefiner ref(hg, k, maxBlockW, std::move(results[idx].part));
        ref.runJetRefinement(3, 8, rng);
        ref.runPairwiseFm(3, rng);
        ref.runCoarseKWayFm(5, 250, rng);
        ref.repairBalance(rng);
        results[idx].km1 = ref.curKm1;
        results[idx].maxW = *std::max_element(ref.blockW.begin(), ref.blockW.end());
        results[idx].feasible = ref.isBalanced();
        results[idx].part = std::move(ref.part);
    };
    runParallelBounded(nThreads, topK, deepPolish);

    std::size_t bestIdx = rank[0];
    for (std::size_t r = 1; r < topK; ++r) {
        const std::size_t idx = rank[r];
        const auto& a = results[idx];
        const auto& b = results[bestIdx];
        if ((a.feasible && !b.feasible) ||
            (a.feasible == b.feasible && (a.km1 < b.km1 || (a.km1 == b.km1 && a.maxW < b.maxW)))) {
            bestIdx = idx;
        }
    }
    return std::move(results[bestIdx].part);
}

inline std::vector<std::uint32_t> runMultilevelCycle(
    const CompactHg& rootHg,
    std::uint32_t k,
    std::uint64_t maxBlockW,
    const std::vector<std::uint32_t>* initialPartition,
    std::uint64_t cycleSeed,
    std::size_t solverThreads) {
    const bool isVCycle = (initialPartition != nullptr);
    SplitMix64 rng(cycleSeed);

    // Asymmetric coarsening:
    //   - Cycle 0 keeps finer granularity (~48*k vertices, cluster cap maxBlockW/6) so
    //     initial partitioning never suffers irreversible cross-module coarsening mistakes.
    //   - Constrained V-cycles merge strictly within blocks down to ~16*k vertices
    //     (cluster cap maxBlockW/4 -> maxBlockW/3) so entire sub-modules can swap cleanly!
    const std::uint32_t targetCoarseNv = std::max<std::uint32_t>(
        k * (isVCycle ? 16u : 48u), isVCycle ? 48u : 128u);
    const std::uint64_t baseClusterW = std::max<std::uint64_t>(
        1, maxBlockW / (isVCycle ? 4u : 6u));
    const std::uint64_t relaxedClusterW = std::max<std::uint64_t>(
        baseClusterW, maxBlockW / (isVCycle ? 3u : 4u));
    const std::uint64_t heavySingletonCap = std::max<std::uint64_t>(
        relaxedClusterW, maxBlockW * 3 / 5);

    std::vector<CompactHg> levels;
    std::vector<std::vector<std::uint32_t>> mappings;
    std::vector<std::uint32_t> curComm;
    std::vector<std::uint32_t> curPart;

    bool useComm = !isVCycle && (rootHg.nv >= 1024);
    if (useComm) {
        curComm = detectBipartiteLouvainCommunities(rootHg, maxBlockW, rng);
    }
    if (isVCycle) {
        curPart = *initialPartition;
    }

    const CompactHg* curHg = &rootHg;
    for (int depth = 0; depth < 28; ++depth) {
        if (curHg->nv <= targetCoarseNv) break;
        const bool commActive = useComm && (curHg->nv > targetCoarseNv * 2);
        const std::uint64_t wCap = (curHg->nv > targetCoarseNv * 2) ? baseClusterW : relaxedClusterW;

        CompactHg nextHg;
        std::vector<std::uint32_t> map;
        std::vector<std::uint32_t> nextComm;
        std::vector<std::uint32_t> nextPart;
        bool ok = coarsenOneLevel(
            *curHg, wCap, heavySingletonCap,
            commActive ? &curComm : nullptr,
            isVCycle ? &curPart : nullptr,
            rng, solverThreads, nextHg, map,
            commActive ? &nextComm : nullptr,
            isVCycle ? &nextPart : nullptr);
        if (!ok && commActive) {
            useComm = false;
            ok = coarsenOneLevel(
                *curHg, wCap, heavySingletonCap, nullptr,
                isVCycle ? &curPart : nullptr,
                rng, solverThreads, nextHg, map, nullptr,
                isVCycle ? &nextPart : nullptr);
        }
        if (!ok && wCap < relaxedClusterW) {
            ok = coarsenOneLevel(
                *curHg, relaxedClusterW, heavySingletonCap, nullptr,
                isVCycle ? &curPart : nullptr,
                rng, solverThreads, nextHg, map, nullptr,
                isVCycle ? &nextPart : nullptr);
        }
        if (!ok) break;
        mappings.push_back(std::move(map));
        levels.push_back(std::move(nextHg));
        if (commActive) curComm = std::move(nextComm);
        if (isVCycle) curPart = std::move(nextPart);
        curHg = &levels.back();
    }

    std::vector<std::uint32_t> part = isVCycle
        ? std::move(curPart)
        : partitionCoarsest(*curHg, k, maxBlockW, rng.next(), solverThreads);

    // On constrained V-cycles, refine directly at the coarsest level so entire
    // intra-block submodules can transfer across islands before uncoarsening!
    if (isVCycle) {
        KWayRefiner topRef(*curHg, k, maxBlockW, std::move(part));
        topRef.repairBalance(rng);
        topRef.runJetRefinement(3, 8, rng);
        topRef.runPairwiseFm(3, rng);
        topRef.runCoarseKWayFm(5, 250, rng);
        topRef.repairBalance(rng);
        part = std::move(topRef.part);
    }

    // Uncoarsen & refine all the way back to rootHg
    const std::size_t numCoarse = levels.size();
    for (std::size_t idx = numCoarse; idx-- > 0;) {
        const CompactHg& lvlHg = (idx == 0) ? rootHg : levels[idx - 1];
        const auto& map = mappings[idx];
        std::vector<std::uint32_t> projected(lvlHg.nv);
        for (std::uint32_t v = 0; v < lvlHg.nv; ++v) projected[v] = part[map[v]];

        KWayRefiner ref(lvlHg, k, maxBlockW, std::move(projected));
        ref.repairBalance(rng);

        const bool isHuge = (lvlHg.nv > 40000);
        const bool isMed = (lvlHg.nv <= 6000);
        ref.runLabelPropagation(isHuge ? 3 : 4, rng);
        ref.runJetRefinement(isHuge ? 2 : 3, isHuge ? 6 : 8, rng);
        ref.runPairwiseFm(isHuge ? 1 : 2, rng);
        if (isMed) ref.runCoarseKWayFm(2, 180, rng);
        ref.runLabelPropagation(2, rng);
        ref.repairBalance(rng);
        part = std::move(ref.part);
    }

    if (numCoarse == 0 && isVCycle) {
        KWayRefiner ref(rootHg, k, maxBlockW, std::move(part));
        ref.repairBalance(rng);
        ref.runJetRefinement(3, 8, rng);
        ref.runPairwiseFm(2, rng);
        ref.runCoarseKWayFm(4, 220, rng);
        ref.repairBalance(rng);
        part = std::move(ref.part);
    }
    return part;
}

} // namespace detail_native_km1

inline std::optional<std::vector<std::uint32_t>> nativePartitionHypergraphKm1(
    std::size_t numVertices,
    std::span<const std::size_t> hyperedgeOffsets,
    std::span<const std::uint32_t> pins,
    std::span<const std::int32_t> edgeWeights,
    std::span<const std::int32_t> vertexWeights,
    std::size_t numBlocks,
    double imbalance,
    std::size_t seed,
    std::size_t solverThreads,
    std::string& error) {
    error.clear();
    if (numVertices == 0)
        return std::vector<std::uint32_t>{};
    if (numBlocks <= 1)
        return std::vector<std::uint32_t>(numVertices, 0);
    if (!detail_native_km1::validateNativeKm1Inputs(
            numVertices, hyperedgeOffsets, pins, edgeWeights, vertexWeights,
            numBlocks, imbalance, error)) {
        return std::nullopt;
    }
    if (numVertices < numBlocks || edgeWeights.empty()) {
        std::vector<std::size_t> order(numVertices);
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return vertexWeights[a] > vertexWeights[b];
        });
        std::vector<std::uint64_t> load(numBlocks, 0);
        std::vector<std::uint32_t> part(numVertices, 0);
        std::uint64_t totalW = 0;
        for (std::size_t v : order) {
            std::size_t best = 0;
            for (std::size_t b = 1; b < numBlocks; ++b) {
                if (load[b] < load[best]) best = b;
            }
            const std::uint64_t w = static_cast<std::uint64_t>(std::max<std::int32_t>(1, vertexWeights[v]));
            part[v] = static_cast<std::uint32_t>(best);
            load[best] += w;
            totalW += w;
        }
        const auto kNoEdge = static_cast<std::uint32_t>(numBlocks);
        const std::uint64_t capNoEdge = detail_native_km1::computeNominalMaxBlockW(totalW, kNoEdge, imbalance);
        if (numVertices >= numBlocks && *std::max_element(load.begin(), load.end()) > capNoEdge) {
            detail_native_km1::CompactHg emptyHg;
            emptyHg.nv = static_cast<std::uint32_t>(numVertices);
            emptyHg.totalW = totalW;
            emptyHg.vw.resize(numVertices);
            for (std::size_t v = 0; v < numVertices; ++v)
                emptyHg.vw[v] = static_cast<std::uint64_t>(std::max<std::int32_t>(1, vertexWeights[v]));
            emptyHg.eOff.assign(1, 0);
            emptyHg.vOff.assign(numVertices + 1, 0);
            detail_native_km1::SplitMix64 rng(static_cast<std::uint64_t>(seed) ^ 0x7a2f1c9b4e8d3065ULL);
            detail_native_km1::KWayRefiner ref(emptyHg, kNoEdge, capNoEdge, std::move(part));
            ref.repairBalance(rng);
            for (int pass = 0; pass < 8 && !ref.isBalanced(); ++pass) {
                bool swapped = false;
                for (std::uint32_t a = 0; a < emptyHg.nv && !swapped; ++a) {
                    const std::uint32_t ba = ref.part[a];
                    if (ref.blockW[ba] <= capNoEdge) continue;
                    for (std::uint32_t b = 0; b < emptyHg.nv; ++b) {
                        const std::uint32_t bb = ref.part[b];
                        if (bb == ba || ref.blockW[bb] >= ref.blockW[ba]) continue;
                        const std::uint64_t wa = emptyHg.vw[a];
                        const std::uint64_t wb = emptyHg.vw[b];
                        if (wa <= wb) continue;
                        const std::uint64_t na = ref.blockW[ba] - wa + wb;
                        const std::uint64_t nb = ref.blockW[bb] - wb + wa;
                        if (std::max(na, nb) < std::max(ref.blockW[ba], ref.blockW[bb])) {
                            ref.part[a] = bb;
                            ref.part[b] = ba;
                            ref.blockW[ba] = na;
                            ref.blockW[bb] = nb;
                            swapped = true;
                            break;
                        }
                    }
                }
                if (!swapped) break;
            }
            part = std::move(ref.part);
        }
        return part;
    }

    using namespace detail_native_km1;
    const auto k = static_cast<std::uint32_t>(numBlocks);
    const CompactHg fullHg = buildInitialHg(numVertices, hyperedgeOffsets, pins, edgeWeights, vertexWeights);
    const std::uint64_t maxBlockW = computeNominalMaxBlockW(fullHg.totalW, k, imbalance);

    // Strip degree-0 isolated vertices before coarsening & IP so they never distort
    // coarsest-level counts or block packing, then pack them LPT into lightest blocks!
    std::vector<std::uint32_t> activeVerts, isoVerts;
    activeVerts.reserve(fullHg.nv);
    std::vector<std::uint32_t> fullToAct(fullHg.nv, UINT32_MAX);
    for (std::uint32_t v = 0; v < fullHg.nv; ++v) {
        if (fullHg.vOff[v] < fullHg.vOff[v + 1]) {
            fullToAct[v] = static_cast<std::uint32_t>(activeVerts.size());
            activeVerts.push_back(v);
        } else {
            isoVerts.push_back(v);
        }
    }

    CompactHg activeHg;
    const CompactHg* solveHg = &fullHg;
    if (!isoVerts.empty() && !activeVerts.empty()) {
        activeHg.nv = static_cast<std::uint32_t>(activeVerts.size());
        activeHg.vw.resize(activeHg.nv);
        activeHg.totalW = 0;
        for (std::uint32_t i = 0; i < activeHg.nv; ++i) {
            activeHg.vw[i] = fullHg.vw[activeVerts[i]];
            activeHg.totalW += activeHg.vw[i];
        }
        activeHg.ne = fullHg.ne;
        activeHg.ew = fullHg.ew;
        activeHg.eOff = fullHg.eOff;
        activeHg.ePins.resize(fullHg.ePins.size());
        for (std::size_t i = 0; i < fullHg.ePins.size(); ++i) {
            activeHg.ePins[i] = fullToAct[fullHg.ePins[i]];
        }
        buildVertexCsr(activeHg);
        solveHg = &activeHg;
    }

    const std::uint64_t baseSeed = static_cast<std::uint64_t>(seed) ^ 0x7a2f1c9b4e8d3065ULL;
    std::vector<std::uint32_t> bestActPart;
    if (solveHg->nv > 0 && solveHg->ne > 0) {
        // Run 2 independent Cycle-0 starts (in parallel when solverThreads >= 2) to eliminate
        // seed variance while remaining 100% deterministic and thread-count invariant!
        constexpr std::size_t kNumInitCycles = 2;
        std::array<std::vector<std::uint32_t>, kNumInitCycles> cParts;
        std::array<std::uint64_t, kNumInitCycles> cKm1s{UINT64_MAX, UINT64_MAX};
        std::array<std::uint64_t, kNumInitCycles> cMaxW{UINT64_MAX, UINT64_MAX};
        const std::size_t outerThreads = (solverThreads >= 2 && solveHg->nv >= 256) ? kNumInitCycles : 1;
        const std::size_t innerThreads = std::max<std::size_t>(1, solverThreads / outerThreads);
        auto runInitCycle = [&](std::size_t ci) {
            const std::uint64_t s = baseSeed ^ (0x94d049bb133111ebULL * static_cast<std::uint64_t>(ci));
            cParts[ci] = runMultilevelCycle(*solveHg, k, maxBlockW, nullptr, s, innerThreads);
            cKm1s[ci] = evaluateKm1(*solveHg, cParts[ci], k);
            std::vector<std::uint64_t> bw(k, 0);
            for (std::uint32_t v = 0; v < solveHg->nv; ++v) bw[cParts[ci][v]] += solveHg->vw[v];
            cMaxW[ci] = *std::max_element(bw.begin(), bw.end());
        };
        runParallelBounded(outerThreads, kNumInitCycles, runInitCycle);
        const bool feas0 = (cMaxW[0] <= maxBlockW);
        const bool feas1 = (cMaxW[1] <= maxBlockW);
        const std::size_t winC =
            (feas1 && !feas0) ||
            (feas1 == feas0 && (cKm1s[1] < cKm1s[0] || (cKm1s[1] == cKm1s[0] && cMaxW[1] < cMaxW[0])))
            ? 1u : 0u;
        bestActPart = std::move(cParts[winC]);
        std::uint64_t bestKm1 = cKm1s[winC];
        auto isActFeas = [&](const std::vector<std::uint32_t>& p) {
            std::vector<std::uint64_t> bw(k, 0);
            std::vector<std::uint32_t> bc(k, 0);
            for (std::uint32_t v = 0; v < solveHg->nv; ++v) {
                bw[p[v]] += solveHg->vw[v];
                ++bc[p[v]];
            }
            for (std::uint32_t b = 0; b < k; ++b) {
                if (bw[b] > maxBlockW && bc[b] > 1) return false;
            }
            return true;
        };
        bool bestActFeas = isActFeas(bestActPart);

        // Up to 2 constrained V-cycles (feasibility-first, strictly non-increasing KM1 cut!)
        for (int vc = 0; vc < 2; ++vc) {
            const std::uint64_t vcSeed = baseSeed ^ (0xd1b54a32d192ed03ULL * static_cast<std::uint64_t>(vc + 1));
            auto nextPart = runMultilevelCycle(*solveHg, k, maxBlockW, &bestActPart, vcSeed, solverThreads);
            const bool nextFeas = isActFeas(nextPart);
            const std::uint64_t nextKm1 = evaluateKm1(*solveHg, nextPart, k);
            if ((nextFeas && !bestActFeas) || (nextFeas == bestActFeas && nextKm1 < bestKm1)) {
                const std::uint64_t gain = (bestKm1 > nextKm1) ? (bestKm1 - nextKm1) : 0;
                const bool improvedFeas = (nextFeas && !bestActFeas);
                bestActPart = std::move(nextPart);
                bestKm1 = nextKm1;
                bestActFeas = nextFeas;
                if (!improvedFeas && bestKm1 > 0 && gain * 1000 < bestKm1) break;
            } else if (bestActFeas) {
                break;
            }
        }
    } else {
        // Zero valid hyperedges after dropping size < 2 edges: LPT greedy balance!
        bestActPart.assign(solveHg->nv, 0);
        std::vector<std::uint32_t> ord(solveHg->nv);
        std::iota(ord.begin(), ord.end(), 0u);
        std::stable_sort(ord.begin(), ord.end(), [&](std::uint32_t a, std::uint32_t b) {
            return solveHg->vw[a] > solveHg->vw[b];
        });
        std::vector<std::uint64_t> load(k, 0);
        for (std::uint32_t v : ord) {
            std::uint32_t bestB = 0;
            for (std::uint32_t b = 1; b < k; ++b) {
                if (load[b] < load[bestB]) bestB = b;
            }
            bestActPart[v] = bestB;
            load[bestB] += solveHg->vw[v];
        }
    }

    std::vector<std::uint32_t> bestPart(numVertices, 0);
    if (solveHg == &fullHg) {
        bestPart = std::move(bestActPart);
    } else {
        std::vector<std::uint64_t> bw(k, 0);
        for (std::size_t i = 0; i < activeVerts.size(); ++i) {
            const std::uint32_t v = activeVerts[i];
            bestPart[v] = bestActPart[i];
            bw[bestActPart[i]] += fullHg.vw[v];
        }
        std::stable_sort(isoVerts.begin(), isoVerts.end(), [&](std::uint32_t a, std::uint32_t b) {
            return fullHg.vw[a] > fullHg.vw[b];
        });
        for (std::uint32_t v : isoVerts) {
            std::uint32_t bestB = 0;
            for (std::uint32_t b = 1; b < k; ++b) {
                if (bw[b] < bw[bestB]) bestB = b;
            }
            bestPart[v] = bestB;
            bw[bestB] += fullHg.vw[v];
        }
        // Final safety check in case an isolated vertex pushed a block over maxBlockW
        bool needFix = false;
        for (std::uint32_t b = 0; b < k; ++b) {
            if (bw[b] > maxBlockW) {
                needFix = true;
                break;
            }
        }
        if (needFix) {
            SplitMix64 rng(baseSeed ^ 0x55aa55aa55aa55aaULL);
            KWayRefiner ref(fullHg, k, maxBlockW, std::move(bestPart));
            ref.repairBalance(rng);
            ref.runLabelPropagation(2, rng);
            bestPart = std::move(ref.part);
        }
    }

    // Canonicalize interchangeable block IDs by ascending minimum member vertex ID.
    std::vector<std::size_t> firstMember(numBlocks, numVertices + 1);
    for (std::size_t i = 0; i < numVertices; ++i) {
        const std::uint32_t b = bestPart[i];
        if (i < firstMember[b]) firstMember[b] = i;
    }
    std::vector<std::uint32_t> order(numBlocks);
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
        return firstMember[a] < firstMember[b];
    });
    std::vector<std::uint32_t> remap(numBlocks, 0);
    for (std::uint32_t dst = 0; dst < numBlocks; ++dst) remap[order[dst]] = dst;
    for (auto& b : bestPart) b = remap[b];
    return bestPart;
}

// Warm-start constrained V-cycle KM1 improvement (preserves caller block IDs without remap).
inline std::optional<std::vector<std::uint32_t>> nativeImprovePartitionHypergraphKm1(
    std::size_t numVertices,
    std::span<const std::size_t> hyperedgeOffsets,
    std::span<const std::uint32_t> pins,
    std::span<const std::int32_t> edgeWeights,
    std::span<const std::int32_t> vertexWeights,
    std::span<const std::uint32_t> initialPartition,
    std::size_t numBlocks,
    double imbalance,
    std::size_t numVcycles,
    std::size_t seed,
    std::size_t solverThreads,
    std::string& error) {
    error.clear();
    if (numBlocks <= 1 || numVertices == 0)
        return std::vector<std::uint32_t>(initialPartition.begin(), initialPartition.end());
    if (initialPartition.size() != numVertices ||
        !detail_native_km1::validateNativeKm1Inputs(
            numVertices, hyperedgeOffsets, pins, edgeWeights, vertexWeights,
            numBlocks, imbalance, error)) {
        error = "Invalid warm-start hypergraph buffer dimensions";
        return std::nullopt;
    }

    using namespace detail_native_km1;
    const auto k = static_cast<std::uint32_t>(numBlocks);
    const CompactHg fullHg = buildInitialHg(numVertices, hyperedgeOffsets, pins, edgeWeights, vertexWeights);
    const std::uint64_t maxBlockW = computeNominalMaxBlockW(fullHg.totalW, k, imbalance);

    std::vector<std::uint32_t> bestPart(numVertices, 0);
    for (std::size_t i = 0; i < numVertices; ++i) {
        bestPart[i] = std::min<std::uint32_t>(initialPartition[i], k - 1);
    }
    if (fullHg.ne == 0) return bestPart;

    const std::size_t cycles = std::max<std::size_t>(1, numVcycles);
    const std::uint64_t baseSeed = static_cast<std::uint64_t>(seed) ^ 0x4f1bbcdcbfa54001ULL;
    std::uint64_t bestKm1 = evaluateKm1(fullHg, bestPart, k);
    auto isFeas = [&](const std::vector<std::uint32_t>& p) {
        std::vector<std::uint64_t> bw(k, 0);
        std::vector<std::uint32_t> bc(k, 0);
        for (std::uint32_t v = 0; v < fullHg.nv; ++v) {
            bw[p[v]] += fullHg.vw[v];
            ++bc[p[v]];
        }
        for (std::uint32_t b = 0; b < k; ++b) {
            if (bw[b] > maxBlockW && bc[b] > 1) return false;
        }
        return true;
    };
    bool bestFeas = isFeas(bestPart);

    for (std::size_t vc = 0; vc < cycles; ++vc) {
        const std::uint64_t vcSeed = baseSeed ^ (0xd1b54a32d192ed03ULL * static_cast<std::uint64_t>(vc + 1));
        auto nextPart = runMultilevelCycle(fullHg, k, maxBlockW, &bestPart, vcSeed, solverThreads);
        const bool nextFeas = isFeas(nextPart);
        const std::uint64_t nextKm1 = evaluateKm1(fullHg, nextPart, k);
        if ((nextFeas && !bestFeas) || (nextFeas == bestFeas && nextKm1 < bestKm1)) {
            bestPart = std::move(nextPart);
            bestKm1 = nextKm1;
            bestFeas = nextFeas;
        } else if (bestFeas) {
            break;
        }
    }
    return bestPart;
}

} // namespace wolvrix::lib::transform::partition

#endif // WOLVRIX_TRANSFORM_GRHSIM_PARTITION_NATIVE_KM1_HPP
