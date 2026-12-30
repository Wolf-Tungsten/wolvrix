#include "native-km1.hpp"
#include "transform/grhsim-partition/mtask.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using wolvrix::lib::transform::partition::nativeImprovePartitionHypergraphKm1;
using wolvrix::lib::transform::partition::nativePartitionHypergraphKm1;
using wolvrix::lib::transform::partition::partitionHypergraphKm1;

void require(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error(msg);
}

std::uint64_t evalKm1(std::size_t nv,
                      const std::vector<std::size_t>& offs,
                      const std::vector<std::uint32_t>& pins,
                      const std::vector<std::int32_t>& ew,
                      const std::vector<std::uint32_t>& part,
                      std::size_t k) {
    require(part.size() == nv, "partition size mismatch");
    for (auto b : part) require(b < k, "block id out of range");
    std::uint64_t km1 = 0;
    std::vector<std::uint32_t> mark(k, 0);
    std::uint32_t stamp = 0;
    for (std::size_t e = 0; e < ew.size(); ++e) {
        ++stamp;
        std::uint32_t lam = 0;
        for (std::size_t i = offs[e]; i < offs[e + 1]; ++i) {
            const std::uint32_t b = part[pins[i]];
            if (mark[b] != stamp) {
                mark[b] = stamp;
                ++lam;
            }
        }
        if (lam > 1) {
            km1 += static_cast<std::uint64_t>(std::max<std::int32_t>(1, ew[e])) * (lam - 1);
        }
    }
    return km1;
}

void verifyBalance(const std::vector<std::int32_t>& vw,
                   const std::vector<std::uint32_t>& part,
                   std::size_t k,
                   double eps,
                   const std::string& label) {
    std::vector<std::uint64_t> bw(k, 0);
    std::vector<std::uint32_t> bc(k, 0);
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < vw.size(); ++i) {
        const std::uint64_t w = static_cast<std::uint64_t>(std::max<std::int32_t>(1, vw[i]));
        total += w;
        bw[part[i]] += w;
        ++bc[part[i]];
    }
    const std::uint64_t cap = std::max<std::uint64_t>(
        (total + k - 1) / k,
        static_cast<std::uint64_t>(std::floor((1.0 + eps) * static_cast<double>(total) / static_cast<double>(k) + 1e-9)));
    for (std::size_t b = 0; b < k; ++b) {
        if (bw[b] > cap && bc[b] > 1) {
            throw std::runtime_error(label + ": block " + std::to_string(b) +
                                     " weight " + std::to_string(bw[b]) + " > cap " + std::to_string(cap));
        }
    }
}

void testEdgeCasesAndErrors() {
    std::string err;
    // Empty
    {
        std::vector<std::size_t> offs{0};
        std::vector<std::uint32_t> pins;
        std::vector<std::int32_t> ew, vw;
        auto r = nativePartitionHypergraphKm1(0, offs, pins, ew, vw, 4, 0.03, 0, 2, err);
        require(r && r->empty(), "empty hypergraph failed");
    }
    // k = 1
    {
        std::vector<std::size_t> offs{0, 2};
        std::vector<std::uint32_t> pins{0, 1};
        std::vector<std::int32_t> ew{10}, vw{5, 7, 3};
        auto r = nativePartitionHypergraphKm1(3, offs, pins, ew, vw, 1, 0.03, 0, 2, err);
        require(r && r->size() == 3 && (*r)[0] == 0 && (*r)[1] == 0 && (*r)[2] == 0, "k=1 failed");
    }
    // Invalid buffers -> nullopt + non-empty error
    {
        std::vector<std::size_t> badOffs{0, 1};
        std::vector<std::uint32_t> pins{0, 1};
        std::vector<std::int32_t> ew{1}, vw{1, 1};
        auto r = nativePartitionHypergraphKm1(2, badOffs, pins, ew, vw, 2, 0.03, 0, 1, err);
        require(!r.has_value() && !err.empty(), "invalid buffer check failed");
    }
    // Malformed non-monotonic interior CSR offsets (P0-01)
    {
        std::vector<std::size_t> badInterior{0, 3, 2};
        std::vector<std::uint32_t> pins{0, 1};
        std::vector<std::int32_t> ew{1, 1}, vw{1, 1};
        auto r1 = nativePartitionHypergraphKm1(2, badInterior, pins, ew, vw, 2, 0.03, 0, 1, err);
        require(!r1.has_value() && !err.empty(), "malformed interior CSR offsets cold-start not rejected");
        std::vector<std::uint32_t> initP{0, 1};
        auto r2 = nativeImprovePartitionHypergraphKm1(2, badInterior, pins, ew, vw, initP, 2, 0.03, 1, 0, 1, err);
        require(!r2.has_value() && !err.empty(), "malformed interior CSR offsets warm-start not rejected");
    }
    // Overflowing numBlocks / non-finite imbalance (P0-02)
    {
        std::vector<std::size_t> offs{0, 2};
        std::vector<std::uint32_t> pins{0, 1};
        std::vector<std::int32_t> ew{1}, vw{1, 1};
        auto r1 = nativePartitionHypergraphKm1(2, offs, pins, ew, vw, std::size_t{1} << 32, 0.03, 0, 1, err);
        require(!r1.has_value() && !err.empty(), "overflowing numBlocks not rejected");
        auto r2 = nativePartitionHypergraphKm1(2, offs, pins, ew, vw, 2, std::numeric_limits<double>::infinity(), 0, 1, err);
        require(!r2.has_value() && !err.empty(), "non-finite imbalance not rejected");
    }
    // No-edge balance repair on LPT-suboptimal weights [3, 3, 2, 2, 2], k=2, eps=0 (P1-02)
    {
        std::vector<std::size_t> offs{0};
        std::vector<std::uint32_t> pins;
        std::vector<std::int32_t> ew;
        std::vector<std::int32_t> vw{3, 3, 2, 2, 2};
        auto r = nativePartitionHypergraphKm1(5, offs, pins, ew, vw, 2, 0.0, 0, 1, err);
        require(r && r->size() == 5, "no-edge LPT balance partition failed");
        verifyBalance(vw, *r, 2, 0.0, "no_edge_exact_6_6");
    }
    // Degenerate all-single-pin edges + clamped non-positive weights
    {
        std::vector<std::int32_t> vw{0, -5, 10, 10, 10, 5, 5, 5};
        std::vector<std::size_t> offs{0, 1, 2};
        std::vector<std::uint32_t> pins{0, 1};
        std::vector<std::int32_t> ew{0, -3};
        auto r = nativePartitionHypergraphKm1(8, offs, pins, ew, vw, 3, 0.10, 0, 2, err);
        require(r && r->size() == 8, "degenerate single-pin failed");
        verifyBalance(vw, *r, 3, 0.10, "degenerate_clamped");
    }
}

void testExactCliquesAndDeterminism() {
    // 8 disconnected modules of 12 vertices each + duplicate pins -> exact KM1 = 0!
    constexpr std::size_t k = 8, modSz = 12, nv = k * modSz;
    std::vector<std::int32_t> vw(nv, 10);
    std::vector<std::size_t> offs{0};
    std::vector<std::uint32_t> pins;
    std::vector<std::int32_t> ew;
    for (std::size_t c = 0; c < k; ++c) {
        for (std::size_t i = 0; i < modSz; ++i) {
            for (std::size_t j = i + 1; j < modSz; ++j) {
                pins.push_back(static_cast<std::uint32_t>(c * modSz + i));
                pins.push_back(static_cast<std::uint32_t>(c * modSz + j));
                pins.push_back(static_cast<std::uint32_t>(c * modSz + i)); // duplicate pin
                offs.push_back(pins.size());
                ew.push_back(25);
            }
        }
    }
    std::string err;
    auto r1 = nativePartitionHypergraphKm1(nv, offs, pins, ew, vw, k, 0.03, 42, 1, err);
    auto r4 = nativePartitionHypergraphKm1(nv, offs, pins, ew, vw, k, 0.03, 42, 4, err);
    require(r1 && r4, "cliques partition failed: " + err);
    require(*r1 == *r4, "thread-invariant determinism failed (threads=1 vs threads=4)");
    verifyBalance(vw, *r4, k, 0.03, "cliques_k8");
    const auto km1 = evalKm1(nv, offs, pins, ew, *r4, k);
    require(km1 == 0, "expected exact km1=0 on disconnected cliques, got " + std::to_string(km1));
}

void testSparseLargeKAndOverflowSafety() {
    // 1. k = 80 (> 64 exercises sparse pin-count path)
    {
        constexpr std::size_t k = 80, nv = 400;
        std::vector<std::int32_t> vw(nv, 10);
        std::vector<std::size_t> offs{0};
        std::vector<std::uint32_t> pins;
        std::vector<std::int32_t> ew;
        for (std::size_t c = 0; c < k; ++c) {
            for (std::size_t i = 0; i < 5; ++i) pins.push_back(static_cast<std::uint32_t>(c * 5 + i));
            offs.push_back(pins.size());
            ew.push_back(100);
        }
        std::string err;
        auto r1 = nativePartitionHypergraphKm1(nv, offs, pins, ew, vw, k, 0.05, 17, 1, err);
        auto r4 = nativePartitionHypergraphKm1(nv, offs, pins, ew, vw, k, 0.05, 17, 4, err);
        require(r1 && r4 && *r1 == *r4, "sparse k=80 determinism failed");
        verifyBalance(vw, *r4, k, 0.05, "sparse_k80");
        require(evalKm1(nv, offs, pins, ew, *r4, k) == 0, "sparse k=80 expected km1=0");
    }
    // 2. int64 overflow-safe total weights (> 12B vertex weight, > 32B edge weight)
    {
        constexpr std::size_t k = 4, nv = 64;
        std::vector<std::int32_t> vw(nv, 200000000);
        std::vector<std::size_t> offs{0};
        std::vector<std::uint32_t> pins;
        std::vector<std::int32_t> ew;
        for (std::size_t c = 0; c < k; ++c) {
            for (std::size_t i = 0; i < 16; ++i) {
                pins.push_back(static_cast<std::uint32_t>(c * 16 + i));
                pins.push_back(static_cast<std::uint32_t>(c * 16 + ((i + 1) % 16)));
                offs.push_back(pins.size());
                ew.push_back(500000000);
            }
        }
        std::string err;
        auto r = nativePartitionHypergraphKm1(nv, offs, pins, ew, vw, k, 0.03, 9, 4, err);
        require(r.has_value(), "overflow weight test failed");
        verifyBalance(vw, *r, k, 0.03, "overflow_weights");
        require(evalKm1(nv, offs, pins, ew, *r, k) == 0, "overflow weight test expected km1=0");
    }
}

void testGridRingSkewedAndWarmStartImprove() {
    std::string err;
    // 1. 16x16 2D grid with strict eps=0.0
    {
        constexpr std::size_t W = 16, H = 16, nv = W * H;
        std::vector<std::int32_t> vw(nv, 1);
        std::vector<std::size_t> offs{0};
        std::vector<std::uint32_t> pins;
        std::vector<std::int32_t> ew;
        for (std::size_t y = 0; y < H; ++y) {
            for (std::size_t x = 0; x < W; ++x) {
                const auto u = static_cast<std::uint32_t>(y * W + x);
                if (x + 1 < W) {
                    pins.push_back(u);
                    pins.push_back(u + 1);
                    offs.push_back(pins.size());
                    ew.push_back(1);
                }
                if (y + 1 < H) {
                    pins.push_back(u);
                    pins.push_back(u + static_cast<std::uint32_t>(W));
                    offs.push_back(pins.size());
                    ew.push_back(1);
                }
            }
        }
        for (std::size_t k : {2ul, 4ul, 8ul}) {
            auto r = nativePartitionHypergraphKm1(nv, offs, pins, ew, vw, k, 0.0, 77, 4, err);
            require(r.has_value(), "grid test failed");
            verifyBalance(vw, *r, k, 0.0, "grid_eps0");
            const auto km1 = evalKm1(nv, offs, pins, ew, *r, k);
            const std::uint64_t bound = (k == 2) ? 18 : ((k == 4) ? 38 : 72);
            require(km1 <= bound, "grid cut quality regression: k=" + std::to_string(k) + " km1=" + std::to_string(km1));
        }
    }

    // 2. Skewed RTL-like multi-module hypergraph (heavy hub + high-weight intra-module buses + weak cross-bus + isolated verts)
    {
        constexpr std::size_t k = 4, modV = 40, isoV = 12, nv = k * modV + isoV;
        std::vector<std::int32_t> vw(nv, 10);
        for (std::size_t c = 0; c < k; ++c) vw[c * modV] = 1200; // heavy array hub per module
        std::vector<std::size_t> offs{0};
        std::vector<std::uint32_t> pins;
        std::vector<std::int32_t> ew;
        for (std::size_t c = 0; c < k; ++c) {
            const auto base = static_cast<std::uint32_t>(c * modV);
            for (std::uint32_t i = 1; i < modV; ++i) {
                pins.push_back(base);
                pins.push_back(base + i);
                pins.push_back(base + 1 + (i % (modV - 1)));
                offs.push_back(pins.size());
                ew.push_back(500);
            }
            // Weak inter-module link
            pins.push_back(base + 1);
            pins.push_back(static_cast<std::uint32_t>(((c + 1) % k) * modV + 1));
            offs.push_back(pins.size());
            ew.push_back(3);
        }

        // Test public partitionHypergraphKm1 API (unconditionally backed by native-km1)
        auto pubPart = partitionHypergraphKm1(nv, offs, pins, ew, vw, k, 0.03, 0, 4, err);
        require(pubPart.has_value(), "partitionHypergraphKm1 failed: " + err);
        verifyBalance(vw, *pubPart, k, 0.03, "rtl_skewed_public_native");
        const auto km1 = evalKm1(nv, offs, pins, ew, *pubPart, k);
        require(km1 == 12, "expected exact weak-link cut 12 on skewed RTL graph, got " + std::to_string(km1));

        // Test warm-start nativeImprovePartitionHypergraphKm1 from a scrambled initial partition!
        std::vector<std::uint32_t> scrambled(nv);
        for (std::size_t i = 0; i < nv; ++i) scrambled[i] = static_cast<std::uint32_t>(i % k);
        const auto badKm1 = evalKm1(nv, offs, pins, ew, scrambled, k);
        auto imp = nativeImprovePartitionHypergraphKm1(nv, offs, pins, ew, vw, scrambled, k, 0.03, 2, 0, 4, err);
        require(imp.has_value(), "nativeImprovePartitionHypergraphKm1 failed: " + err);
        verifyBalance(vw, *imp, k, 0.03, "rtl_warmstart_improve");
        const auto impKm1 = evalKm1(nv, offs, pins, ew, *imp, k);
        require(impKm1 < badKm1 / 10, "expected dramatic warm-start improvement, got " + std::to_string(impKm1));
    }
}

} // namespace

int main() {
    testEdgeCasesAndErrors();
    testExactCliquesAndDeterminism();
    testSparseLargeKAndOverflowSafety();
    testGridRingSkewedAndWarmStartImprove();
    std::cout << "grhsim-native-km1-test: PASS\n";
    return 0;
}
