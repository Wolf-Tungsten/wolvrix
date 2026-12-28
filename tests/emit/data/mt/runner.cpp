#include "grhsim_top.hpp"
#include "grhsim_top_runtime.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
std::uint32_t observedA, observedB;

void require(bool ok) {
    if (!ok) throw std::runtime_error("multithreaded simulation mismatch");
}
#ifdef PARALLEL_MODEL
// Step 1 waits on lane 1. Step 2 may bypass it, step 3 may not.
// A join on lane 1 must see both branches, including after recalibration.
void checkPlan(const grh_runtime::ScheduleOptions& options) {
    using namespace grh_runtime;
    static_assert(ComputePlan::updatedCost(0, 0) == 1);
    static_assert(ComputePlan::updatedCost(0, 20) == 20);
    static_assert(ComputePlan::updatedCost(20, 7) == 16);
    static_assert(ComputePlan::updatedCost(16, 32) == 20);
    static_assert(ComputePlan::updatedCost(1, 0) == 1);
    std::uint8_t active = 0x24;
    require(Sync<false>::orByte(active, 0) == 0x24 && active == 0x24);
    require(Sync<false>::orByte(active, 0x03) == 0x24 && active == 0x27);
    struct Values {
        unsigned producer = 0, left = 0, right = 0, chained = 0, tail = 0, joined = 0;
        bool fail = false;
        bool forceBypass = false;
        std::atomic<bool> bypassed{false};
    };
    static constexpr ComputePlan::Task tasks[] = {
        {[](void* p) {
             auto& v = *static_cast<Values*>(p);
             if (v.fail) throw std::logic_error("producer");
             if (v.forceBypass) {
                 const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                 while (!v.bypassed.load()) {
                     require(std::chrono::steady_clock::now() < limit);
                     std::this_thread::yield();
                 }
             }
             return ++v.producer > 1;
         }, 1, 0},
        {[](void* p) {
             auto& v = *static_cast<Values*>(p);
             v.left += v.producer;
             return false;
         }, 0, 1},
        {[](void* p) {
             auto& v = *static_cast<Values*>(p);
             return ++v.right == 1;
         }, 0, 1},
        {[](void* p) {
             auto& v = *static_cast<Values*>(p);
             v.chained += v.right;
             if (v.forceBypass) v.bypassed.store(true);
             return false;
         }, 0, 2},
        {[](void* p) {
             auto& v = *static_cast<Values*>(p);
             v.tail += v.left;
             return false;
         }, 0, 3},
        {[](void* p) {
             auto& v = *static_cast<Values*>(p);
             v.joined += v.tail + v.chained;
             return false;
         }, 1, 5},
    };
    static constexpr std::uint32_t inputs[] = {0, 2, 1, 4, 3};
    ThreadPool pool(GRHSIM_SIM_THREADS, options);
    const auto& topology = pool.topology();
    require(topology.ccdCount == GRHSIM_SIM_GROUPS);
    for (unsigned lane = 0; lane < GRHSIM_SIM_THREADS; ++lane)
        require(topology.threadCcd[lane] == lane / GRHSIM_SIM_GROUP_CORES);
    if (!options.pin) require(!topology.valid);
    if (!topology.valid || GRHSIM_SIM_GROUPS == 1) require(!pool.cacheGroupSize());
    if (!options.locality) {
        require(!pool.cacheGroupSize());
    } else if (topology.valid && GRHSIM_SIM_GROUPS > 1) {
        require(pool.cacheGroupSize() == GRHSIM_SIM_GROUP_CORES);
    }
    std::array<std::uint8_t, 18> dst{}, src{};
    dst.fill(1);
    src.fill(2);
    src[9] = 0;
    Sync<true>::drain<15>(dst.data() + 1, src.data() + 1);
    for (unsigned i = 0; i < src.size(); ++i) {
        const bool inside = i && i < 16;
        require(dst[i] == (inside && i != 9 ? 3 : 1));
        require(src[i] == (inside ? 0 : 2));
    }
    std::array<std::uint8_t, 71> first{}, second{}, combined{};
    combined.fill(1);
    for (unsigned index = 0; index < first.size(); ++index) {
        first[index] = index & 2;
        second[index] = index & 4;
    }
    Sync<true>::drain<67>(combined.data() + 1, first.data() + 1, second.data() + 1);
    for (unsigned index = 0; index < first.size(); ++index) {
        const bool inside = index && index < 68;
        require(combined[index] == (inside ? 1 | (index & 6) : 1));
        require(first[index] == (inside ? 0 : index & 2));
        require(second[index] == (inside ? 0 : index & 4));
    }
    const auto shortStrip = []<std::size_t Bytes>() {
        for (unsigned sources = 0; sources < 4; ++sources) {
            std::array<std::uint8_t, Bytes + 2> target, left, right;
            target.fill(1);
            left.fill(2);
            right.fill(4);
            for (std::size_t index = 1; index <= Bytes; ++index) {
                left[index] = (sources & 1) && index == Bytes ? 2 : 0;
                right[index] = (sources & 2) && index == 1 ? 4 : 0;
            }
            for (unsigned pass = 0; pass < 2; ++pass) {
                Sync<true>::drain<Bytes>(target.data() + 1, left.data() + 1,
                                         sources & 2 ? right.data() + 1 : nullptr);
                for (std::size_t index = 0; index < target.size(); ++index) {
                    const bool inside = index && index <= Bytes;
                    const auto bits = (index == Bytes ? (sources & 1) * 2 : 0) |
                                      (index == 1 ? (sources & 2) * 2 : 0);
                    require(target[index] == (1 | bits));
                    require(left[index] == (inside ? 0 : 2));
                    require(right[index] == (inside ? 0 : 4));
                }
            }
        }
    };
    shortStrip.template operator()<1>();
    shortStrip.template operator()<3>();
    shortStrip.template operator()<5>();
    shortStrip.template operator()<8>();
    ComputePlan plan;
    Values blocked;
    blocked.forceBypass = true;
    require(plan.run(pool, &blocked, 0, tasks, inputs));
    require(blocked.joined == 2 && blocked.right == 1 && blocked.chained == 1 && blocked.tail == 1);
    // Alternate lanes across several progress lines. Exercise an exception
    // before the last publication, then reuse the pool for a shorter plan.
    struct Chain {
        unsigned current, fail;
        bool again = true;
        std::array<unsigned, GRHSIM_SIM_THREADS> committed{};
    };
    constexpr auto commit = [](void* p, std::uint32_t lane) {
        auto& c = *static_cast<Chain*>(p);
        require(c.current == 32);
        ++c.committed[lane];
        return !c.again && lane == 1;
    };
    std::array<ComputePlan::Task, 32> chain{};
    std::array<std::uint32_t, 31> edges{};
    for (unsigned i = 0; i < chain.size(); ++i) {
        chain[i] = {[](void* p) {
            auto& c = *static_cast<Chain*>(p);
            if (c.current == c.fail) throw std::logic_error("chain");
            return ++c.current == 32 && c.again;
        }, i % 2, i};
        if (i) edges[i - 1] = i - 1;
    }
    ComputePlan longer;
    // Exercise both sides of a two-group cut before and after resampling.
    if (pool.cacheGroupSize() && 2 * pool.cacheGroupSize() == GRHSIM_SIM_THREADS) {
        // All tasks start on one lane. After calibration the measured load
        // must spill across groups, even though no static edge crosses them.
        static thread_local unsigned currentLane;
        pool.run(1, [](void*, std::uint32_t lane) {
            currentLane = lane;
            return false;
        }, nullptr);
        struct Distribution {
            std::array<unsigned, GRHSIM_SIM_THREADS> count{};
        };
        std::array<ComputePlan::Task, 64> independent;
        independent.fill({[](void* ptr) {
            ++static_cast<Distribution*>(ptr)->count[currentLane];
            return false;
        }, 0, 0});
        ComputePlan migrating;
        for (unsigned i = 0; i <= 256; ++i) {
            Distribution dist;
            require(!migrating.run(pool, &dist, 512 + i, independent, {}));
            unsigned first = 0, second = 0;
            for (unsigned t = 0; t < dist.count.size(); ++t)
                (t < pool.cacheGroupSize() ? first : second) += dist.count[t];
            require(first + second == independent.size());
            if (i < 256) require(!second);
            else require(first && second);
        }

        auto across = chain;
        for (auto& task : across) task.home *= pool.cacheGroupSize();
        // A remote consumer and a local sibling both need the producer.
        // The join must observe both paths after measured reordering.
        struct Fork {
            unsigned input, shared = 0, local = 0, remote = 0, joined = 0;
        };
        const auto other = static_cast<std::uint32_t>(pool.cacheGroupSize());
        const ComputePlan::Task fork[] = {
            {[](void* p) {
                 auto& v = *static_cast<Fork*>(p);
                 v.shared = v.input;
                 return false;
             }, 0, 0},
            {[](void* p) {
                 auto& v = *static_cast<Fork*>(p);
                 v.local = v.shared + 1;
                 return false;
             }, 0, 1},
            {[](void* p) {
                 auto& v = *static_cast<Fork*>(p);
                 v.remote = 2 * v.shared;
                 return false;
             }, other, 2},
            {[](void* p) {
                 auto& v = *static_cast<Fork*>(p);
                 v.joined = v.local + v.remote;
                 return false;
             }, other, 4},
        };
        constexpr std::uint32_t predecessors[] = {0, 0, 1, 2};
        ComputePlan branched;
        ComputePlan paired;
        for (unsigned round = 1; round <= 390; ++round) {
            const auto eval = round < 257 ? 32767 + round : 65535 + round;
            Chain chainState{0, 32, false};
            require(paired.run(pool, &chainState, eval, across, edges, commit));
            for (auto count : chainState.committed) require(count == 1);
            Fork forkState{round};
            require(!branched.run(pool, &forkState, eval, fork, predecessors));
            require(forkState.joined == 3 * round + 1);
        }
    }
    for (auto fail : {16U, 29U, 32U}) {
        Chain c{0, fail};
        try {
            require(longer.run(pool, &c, 0, chain, edges, commit));
            require(c.current == 32 && c.fail == 32);
        } catch (const std::logic_error& error) {
            require(c.current == fail && c.fail < 32 && std::string_view(error.what()) == "chain");
        }
        // Only an exception cancels a commit. The last Compute step can
        // request another round even when no commit requests one.
        for (auto count : c.committed) require(count == (fail == 32 ? 1U : 0U));
    }
    // Exercise a parked pool, the sampling path, and the commit reduction.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    for (auto eval : {1U, 32768U}) {
        for (bool again : {false, true}) {
            Chain c{0, 32, again};
            require(longer.run(pool, &c, eval, chain, edges, commit));
            for (auto count : c.committed) require(count == 1);
        }
    }
    for (unsigned i = 0; i < 410; ++i) {
        Values values;
        values.fail = i == 0 || i == 259 || i == 350;
        try {
            const auto eval = i < 270 ? 32768 + i : i < 340 ? 100000 + i : 170000 + i;
            require(plan.run(pool, &values, eval, tasks, inputs));
            require(!values.fail && values.producer == 1 && values.left == 1 && values.right == 1 &&
                    values.chained == 1 && values.tail == 1 && values.joined == 2);
        } catch (const std::logic_error& error) {
            require(values.fail && std::string_view(error.what()) == "producer");
        }
    }
}

void checkFileOrder() {
    using grh_runtime::arg;
    grh_runtime::Runtime runtime("file-order");
    const auto fd = runtime.open("ordered.txt", "w");
    require(fd != 0);
    const auto descriptor = arg(fd, 32, false);
    runtime.taskOrdered(0, "fwrite", {descriptor, arg("start")});
    runtime.setParallelCompute();
    runtime.taskOrdered(5, "fclose", {descriptor});
    runtime.taskOrdered(4, "fflush", {descriptor});
    std::string value = "b";
    runtime.taskOrdered(2, "fwrite", {descriptor, arg(value)});
    value = "c";
    runtime.taskOrdered(2, "fwrite", {descriptor, arg(value)});
    value = "a";
    runtime.taskOrdered(1, "fwrite", {descriptor, arg(value)});
    value = "changed";
    runtime.endParallelCompute();
    std::string line;
    require(std::getline(std::ifstream("ordered.txt"), line) && line == "startabc");
}
#endif
} // namespace

extern "C" void mix(std::uint32_t x, std::uint32_t* y) {
    *y = x * 1664525U + 1013904223U;
}

extern "C" void observe_a(std::uint32_t x) { observedA = observedA * 31 + x; }
extern "C" void observe_b(std::uint32_t x) { observedB = observedB * 17 + x; }

int main(int argc, char** argv) {
    GrhSIM_top::RuntimeOptions options;
    const std::string_view mode = argc > 1 ? argv[1] : "";
    options.schedule.pin = mode != "unpinned";
    options.schedule.locality = mode != "flat";
#ifdef PARALLEL_MODEL
    checkFileOrder();
    checkPlan(options.schedule);
#endif
#if defined(__linux__)
    if (argc == 3) {
        cpu_set_t mask;
        require(sched_getaffinity(0, sizeof(mask), &mask) == 0);
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (!CPU_ISSET(cpu, &mask)) continue;
            CPU_ZERO(&mask);
            CPU_SET(cpu, &mask);
            require(sched_setaffinity(0, sizeof(mask), &mask) == 0);
#ifdef PARALLEL_MODEL
            grh_runtime::ThreadPool restricted(GRHSIM_SIM_THREADS);
            require(!restricted.topology().valid && !restricted.cacheGroupSize());
            require(restricted.topology().ccdCount == GRHSIM_SIM_GROUPS);
#endif
            break;
        }
    }
    cpu_set_t initialMask;
    require(sched_getaffinity(0, sizeof(initialMask), &initialMask) == 0);
#endif
    auto model = std::make_unique<GrhSIM_top>(options);
    model->init();
#if defined(__linux__)
    cpu_set_t runningMask;
    require(sched_getaffinity(0, sizeof(runningMask), &runningMask) == 0);
#endif
    for (unsigned round = 0; round < 3; ++round) {
        model->clk = 0;
        model->reset = round == 0;
        model->eval();
        model->clk = 1;
        model->eval();
        require(model->step_q == round);
        model->prepare_fork();
#if defined(__linux__)
        cpu_set_t currentMask;
        require(sched_getaffinity(0, sizeof(currentMask), &currentMask) == 0);
        require(CPU_EQUAL(&initialMask, &currentMask));
#endif
#if defined(__linux__) && !__has_feature(thread_sanitizer)
        const auto child = fork();
        if (!child) alarm(15);
#endif
        model->resume_after_fork();
#if defined(__linux__)
        require(sched_getaffinity(0, sizeof(currentMask), &currentMask) == 0);
        require(CPU_EQUAL(&runningMask, &currentMask));
#endif
#if defined(__linux__) && !__has_feature(thread_sanitizer)
        require(child >= 0);
        if (!child) {
            model->reset = 0;
            model->clk = 0;
            model->eval();
            model->clk = 1;
            model->eval();
            require(model->step_q == round + 1);
            model.reset();
            _exit(0);
        }
        int status = 0;
        require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
#endif
        require(model->step_q == round);
    }
    model.reset();
    observedA = observedB = 0;
    model = std::make_unique<GrhSIM_top>(options);
    model->init();
    // Reach the first calibration during the clocked part of the test.
    for (unsigned i = 0; i < 32768 - 2048; ++i) model->eval();
    model->configure_waveform(true, "trace.fst");
    require(model->waveform_enabled());
    auto* state = std::fopen("state.txt", "w");
    require(state);
    std::array<std::uint32_t, 12> lanes{};
    std::array<std::uint32_t, 8> mem{};
    std::uint32_t a = 0, b = 0, peeled = 0, priority = 0, derived = 0;
    unsigned _BitInt(96) wide = 0;
    std::uint32_t swapA = 0, swapB = 0, masked = 0, step = 0;
    std::uint32_t seed = 41;
    for (unsigned i = 0; i < 1536; ++i) {
        seed = seed * 1103515245U + 12345U;
        model->data = seed;
        model->reset = i % 97 == 0;
        for (unsigned high : {0U, 1U}) {
            model->clk = high;
            model->aux = high && (seed & 0x1000);
            model->eval();
            // Check old-state reads, blocking DPI outputs and convergence independently of the 1T model.
            const auto mixed = [&](unsigned j) {
                return (lanes[j] ^ (seed + j)) * 1664525U + 1013904223U;
            };
            if (high) {
                if (seed & 4) masked = (masked & 0xffff0000U) | (swapA & 0xffffU);
                if (seed & 8) masked = (masked & 0xff0000ffU) | ((seed >> 16) << 8);
                if (model->aux && (seed & 16)) masked = (masked & 0xffff00ffU) | ((step & 255U) << 8);
                const auto previous = swapA;
                swapA = model->reset ? 0xfeed : swapB;
                swapB = model->reset ? 0x1234 : previous;
                step = model->reset ? 0 : step + 1;
                auto next = lanes;
                for (unsigned j = 0; j < lanes.size(); ++j)
                    next[j] = model->reset ? j : mixed(j) + lanes[(j + 11) % 12] + j;
                lanes = next;
                if (seed & 8) mem[seed & 7] = a ^ b;
                priority = (model->aux && (seed & 32)) ? a : (seed & 16) ? b : seed;
                if (seed & 128) peeled = model->aux ? ~peeled : seed;
                using Wide = decltype(wide);
                wide = model->reset ? 0 : ((wide << 33) | (wide >> 63)) +
                    ((Wide(a) << 64) | (Wide(b) << 32) | seed);
                const auto old = a;
                a = model->reset ? 0 : b + seed;
                b = model->reset ? 1 : old ^ seed;
                derived += (~old & a) & 1;
            }
            std::uint32_t hash = 0;
            for (unsigned j = 0; j < lanes.size(); ++j) hash ^= mixed(j);
            require(model->swap_a == swapA && model->swap_b == swapB);
            require(model->top_check == (step ^ masked) * 1664525U + 1013904223U);
            require(model->masked == masked && model->step_q == step);
            require(model->wide == wide && model->hash == hash && model->feedback == a + b);
            require(model->readback == mem[seed & 7] && model->priority_q == priority);
            require(model->peeled == peeled && model->derived == derived);
            model->dump_waveform(2 * i + high);
            std::printf("ports %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                        unsigned(model->wide >> 64), unsigned(model->wide >> 32), unsigned(model->wide),
                        model->hash, model->readback, model->priority_q, model->feedback, model->peeled,
                        model->derived, observedA, observedB);
            model->dumpState(state);
        }
        if (i == 1343) {
            model->configure_waveform(false);
            using Status = GrhSIM_top::BackdoorStatus;
            std::array<std::uint32_t, 12> ids;
            ids.fill(UINT32_MAX);
            std::ifstream index("backdoor-index.tsv");
            std::string row;
            while (std::getline(index, row))
                for (unsigned j = 0; j < lanes.size(); ++j)
                    if (row.find("\ttop.q" + std::to_string(j) + "\t") != row.npos)
                        ids[j] = static_cast<std::uint32_t>(std::stoul(row));
            const auto checkLanes = [&] {
                for (unsigned j = 0; j < lanes.size(); ++j) {
                    std::uint64_t value[1]{};
                    require(model->backdoor_read_logic(ids[j], value) == Status::ok && value[0] == lanes[j]);
                }
            };
            checkLanes();
            std::vector<unsigned char> image;
            model->save_snapshot([&](void* p, std::size_t size) {
                auto* first = static_cast<unsigned char*>(p);
                image.insert(image.end(), first, first + size);
            });
            if (argc > 1) {
                std::uint64_t sentinel[]{~lanes.front()};
                require(model->backdoor_write_logic(ids.front(), sentinel) == Status::ok);
                std::uint64_t observed[1]{};
                require(model->backdoor_read_logic(ids.front(), observed) == Status::ok &&
                        observed[0] == sentinel[0]);
                model.reset();
                model = std::make_unique<GrhSIM_top>(options);
                model->init();
                std::size_t pos = 0;
                model->load_snapshot([&](void* p, std::size_t size) {
                    require(pos + size <= image.size());
                    std::memcpy(p, image.data() + pos, size);
                    pos += size;
                });
                require(pos == image.size());
                checkLanes();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
    }
    require(std::fclose(state) == 0 && observedA && observedB);
}
