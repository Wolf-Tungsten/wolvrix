#include "core/attributes.hpp"
#include "core/transform.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "ingest/ingest.hpp"
#include "transform/grhsim-emit/shape.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/grhsim-partition/shape.hpp"
#include "transform/pass_factory.hpp"
#include "../../lib/transform/grhsim-event-session.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace wolvrix::lib;
using namespace core;
namespace fs = std::filesystem;
namespace partition = transform::partition;

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

std::string readFile(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(bool(file), "cannot open " + path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}

void writeFile(const fs::path& path, std::string_view content) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    require(bool(file), "cannot write " + path.string());
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
    require(bool(file), "write failed " + path.string());
}

// ============================================================================
// Suite A (Tests 1, 2, 3, 4, 5, 7, 8):
//   T1: Cancelling multi-writer masked scalars (32-bit & 96-bit wide)
//   T2: Simultaneous overlapping array-port writes (3 ports, colliding indices)
//   T3: Local AND remote readers of the same exported states + negedge swap
//   T4: Mixed $fatal, $finish, stateful DPI, stateless DPI, $write/$fwrite
//   T5: Multi-round latch, derived clock, gated clock, Top-reader feedback
//   T7: Snapshot/restore & backdoor after exported activation + FST waveform
//   T8: Guard-group leader/follower & split physical-byte wakeups
// ============================================================================
constexpr std::string_view kCoreSuiteSv = R"SV(
(* grhsim_stateless *) import "DPI-C" function void hrc_mix(input int unsigned x, output int unsigned y);
import "DPI-C" function void hrc_obs_a(input int unsigned seq, input int unsigned v);
import "DPI-C" function void hrc_obs_b(input int unsigned seq, input int unsigned v);

module top(
    input  logic        clk,
    input  logic        aux,
    input  logic        gate,
    input  logic        reset,
    input  logic        restore_en,
    input  logic        guard_en,
    input  logic        done_finish,
    input  logic        done_fatal,
    input  logic [31:0] data,
    output logic [31:0] counter,
    output logic [31:0] masked_cancel,
    output logic [95:0] wide_cancel,
    output logic [31:0] left,
    output logic [31:0] right,
    output logic [31:0] divided,
    output logic [31:0] sampled,
    output logic [31:0] sram_xor,
    output logic [31:0] local_obs,
    output logic [31:0] remote_sum,
    output logic [31:0] guard_sum,
    output logic [31:0] top_check,
    output logic [31:0] falling
);
    // T5: Transparent latch + derived clock + gated clock + Top-reader feedback
    logic hold;
    always_latch if (!clk) hold <= gate;

    always @(posedge clk) counter <= reset ? 32'd0 : counter + 32'd1;
    always @(posedge counter[1]) divided <= reset ? 32'd0 : divided + counter;
    always @(posedge (clk & hold)) sampled <= counter;

    // T4: Ordered terminal effects ($finish / $fatal) interleaved with DPI & $write
    always @(posedge clk) begin
        if (data[2]) $write("pre %0h ", counter);
        if (done_finish) $finish;
        if (done_fatal)  $fatal(1, "hrc_fatal %0h", counter);
        if (done_finish || done_fatal) $write("post_term ");
        if (!done_finish && !done_fatal && data[3]) hrc_obs_a(counter, masked_cancel);
    end

    // T1: Cancelling multi-writer masked 32-bit scalar & 96-bit wide scalar
    // On restore_en=1, final writer restores exact pre-edge value Q (cancel!).
    always @(posedge clk) begin
        if (reset) begin
            masked_cancel <= 32'h1357_2468;
            wide_cancel   <= 96'h0123_4567_89ab_cdef_fedc_ba98;
        end else begin
            if (data[0]) masked_cancel[15:0]  <= data[15:0] ^ counter[15:0];
            if (data[1]) masked_cancel[23:8]  <= data[31:16] + 16'h00a5;
            if (restore_en) masked_cancel     <= masked_cancel;

            if (data[4]) wide_cancel[31:0]    <= wide_cancel[31:0] ^ data;
            if (data[5]) wide_cancel[79:48]   <= wide_cancel[79:48] + counter;
            if (restore_en) wide_cancel       <= wide_cancel;
        end
    end

    // T3: Cross-island negedge swap
    always @(negedge clk) begin
        left  <= reset ? 32'd17 : right;
        right <= reset ? 32'd29 : left;
    end

    // T2: Simultaneous overlapping 3-port array writes (colliding indices)
    logic [31:0] sram [0:15];
    wire [3:0] idx0 = data[3:0];
    wire [3:0] idx1 = data[7] ? data[3:0] : data[11:8];
    wire [3:0] idx2 = data[8] ? data[3:0] : data[15:12];
    always @(posedge clk) begin
        if (data[9])  sram[idx0] <= (counter ^ data) + 32'h11;
        if (data[10]) sram[idx1] <= (sram[idx1] & 32'hffff_0000) | {16'd0, masked_cancel[15:0] ^ data[31:16]};
        if (data[11]) sram[idx2] <= (sram[idx2] & 32'h0000_ffff) | {left[15:0] + right[15:0], 16'd0};
    end

    // T3: Local reader (co-located with counter/masked_cancel/sram)
    wire [31:0] sram_r0 = sram[idx0];
    wire [31:0] sram_r1 = sram[idx1];
    wire [31:0] sram_r2 = sram[idx2];
    assign local_obs = counter ^ masked_cancel ^ wide_cancel[31:0] ^ wide_cancel[95:64] ^ sram_r0;
    always @(negedge clk) falling <= sram_r1 + masked_cancel;

    // T5: Combinational stateless DPI feeding Top output (exercises Top continuation)
    always_comb hrc_mix(counter ^ masked_cancel ^ wide_cancel[63:32], top_check);

    // T4: Secondary clock ordered DPI + $fwrite
    always @(posedge aux) begin
        if (data[6]) begin
            hrc_obs_b(counter, sram_r2);
            $fwrite(32'd1, "aux %0h %0h\n", counter, masked_cancel);
        end
    end

    // T3: 64 distributed remote reader/writer lanes spread across all islands
    logic [31:0] pipe [0:63];
    for (genvar i = 0; i < 64; i++) begin : rlanes
        logic [31:0] mixed;
        wire [31:0] wide_slice = (i % 3 == 0) ? wide_cancel[31:0] :
                                 (i % 3 == 1) ? wide_cancel[63:32] : wide_cancel[95:64];
        always_comb hrc_mix(pipe[(i + 63) % 64] ^ masked_cancel ^ wide_slice + i, mixed);
        always @(posedge clk) begin
            if (reset)
                pipe[i] <= 32'h1000 + i;
            else if (data[i % 32])
                pipe[i] <= mixed ^ sram[(idx0 + i) & 4'd15] ^ ((i % 2) != 0 ? left : right) ^ counter;
            if (data[12] && i < 4)
                $display("rlane %0d %0h", i, pipe[i]);
        end
    end

    // T8: Guard-group leader/follower cluster (64 flops gated by shared guard_en)
    // With -capacity=1, tasks cross byte boundaries (slotBegin % 8 != 0).
    logic [31:0] gbank [0:63];
    for (genvar g = 0; g < 64; g++) begin : glanes
        always @(posedge clk) begin
            if (reset)
                gbank[g] <= 32'h2000 + g;
            else if (guard_en)
                gbank[g] <= gbank[g] + masked_cancel + sram[g & 4'd15] + g;
        end
    end

    // XOR reductions so every lane & SRAM entry is externally observable
    assign remote_sum = pipe[0] ^ pipe[1] ^ pipe[2] ^ pipe[3] ^ pipe[4] ^ pipe[5] ^ pipe[6] ^ pipe[7] ^
                        pipe[8] ^ pipe[9] ^ pipe[10] ^ pipe[11] ^ pipe[12] ^ pipe[13] ^ pipe[14] ^ pipe[15] ^
                        pipe[16] ^ pipe[17] ^ pipe[18] ^ pipe[19] ^ pipe[20] ^ pipe[21] ^ pipe[22] ^ pipe[23] ^
                        pipe[24] ^ pipe[25] ^ pipe[26] ^ pipe[27] ^ pipe[28] ^ pipe[29] ^ pipe[30] ^ pipe[31] ^
                        pipe[32] ^ pipe[33] ^ pipe[34] ^ pipe[35] ^ pipe[36] ^ pipe[37] ^ pipe[38] ^ pipe[39] ^
                        pipe[40] ^ pipe[41] ^ pipe[42] ^ pipe[43] ^ pipe[44] ^ pipe[45] ^ pipe[46] ^ pipe[47] ^
                        pipe[48] ^ pipe[49] ^ pipe[50] ^ pipe[51] ^ pipe[52] ^ pipe[53] ^ pipe[54] ^ pipe[55] ^
                        pipe[56] ^ pipe[57] ^ pipe[58] ^ pipe[59] ^ pipe[60] ^ pipe[61] ^ pipe[62] ^ pipe[63];
    assign guard_sum  = gbank[0] ^ gbank[1] ^ gbank[2] ^ gbank[3] ^ gbank[4] ^ gbank[5] ^ gbank[6] ^ gbank[7] ^
                        gbank[8] ^ gbank[9] ^ gbank[10] ^ gbank[11] ^ gbank[12] ^ gbank[13] ^ gbank[14] ^ gbank[15] ^
                        gbank[16] ^ gbank[17] ^ gbank[18] ^ gbank[19] ^ gbank[20] ^ gbank[21] ^ gbank[22] ^ gbank[23] ^
                        gbank[24] ^ gbank[25] ^ gbank[26] ^ gbank[27] ^ gbank[28] ^ gbank[29] ^ gbank[30] ^ gbank[31] ^
                        gbank[32] ^ gbank[33] ^ gbank[34] ^ gbank[35] ^ gbank[36] ^ gbank[37] ^ gbank[38] ^ gbank[39] ^
                        gbank[40] ^ gbank[41] ^ gbank[42] ^ gbank[43] ^ gbank[44] ^ gbank[45] ^ gbank[46] ^ gbank[47] ^
                        gbank[48] ^ gbank[49] ^ gbank[50] ^ gbank[51] ^ gbank[52] ^ gbank[53] ^ gbank[54] ^ gbank[55] ^
                        gbank[56] ^ gbank[57] ^ gbank[58] ^ gbank[59] ^ gbank[60] ^ gbank[61] ^ gbank[62] ^ gbank[63];
    assign sram_xor   = sram[0] ^ sram[1] ^ sram[2] ^ sram[3] ^ sram[4] ^ sram[5] ^ sram[6] ^ sram[7] ^
                        sram[8] ^ sram[9] ^ sram[10] ^ sram[11] ^ sram[12] ^ sram[13] ^ sram[14] ^ sram[15];
endmodule
)SV";

constexpr std::string_view kCoreDriverCpp = R"CPP(
#include "grhsim_top.hpp"
#include "grhsim_top_runtime.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

static void require(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}

static std::vector<std::uint64_t> g_dpi_trace;
static GrhSIM_top* g_exiting = nullptr;
static const char* g_exit_dump = "finish.txt";

extern "C" void hrc_mix(std::uint32_t x, std::uint32_t* y) {
    *y = x * 0x34567891u + 7u;
}

extern "C" void hrc_obs_a(std::uint32_t seq, std::uint32_t v) {
    g_dpi_trace.push_back((UINT64_C(1) << 62) | (static_cast<std::uint64_t>(seq) << 32) | v);
    std::printf("obs_a %u %08x\n", seq, v);
}

extern "C" void hrc_obs_b(std::uint32_t seq, std::uint32_t v) {
    g_dpi_trace.push_back((UINT64_C(2) << 62) | (static_cast<std::uint64_t>(seq) << 32) | v);
    std::printf("obs_b %u %08x\n", seq, v);
}

static void onExitDump() {
    if (!g_exiting) return;
    std::FILE* f = std::fopen(g_exit_dump, "w");
    if (f) {
        g_exiting->dumpState(f);
        std::fclose(f);
    }
    delete g_exiting;
    g_exiting = nullptr;
}

static std::uint32_t findStateId(const std::string& name) {
    std::ifstream file("backdoor-index.tsv");
    std::string row;
    while (std::getline(file, row)) {
        if (row.find("\ttop." + name + "\t") != std::string::npos)
            return static_cast<std::uint32_t>(std::stoul(row));
    }
    throw std::runtime_error("missing backdoor state " + name);
}

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "normal";
    auto model = std::make_unique<GrhSIM_top>();
    model->init();
    model->eval();

    using Status = GrhSIM_top::BackdoorStatus;
    const auto counterId = findStateId("counter");
    std::uint64_t word[]{13};
    require(model->backdoor_write_logic(counterId, word) == Status::ok, "backdoor_write failed");

    if (mode == "finish" || mode == "fatal") {
        g_exit_dump = (mode == "finish") ? "finish.txt" : "fatal.txt";
        g_exiting = model.release();
        require(std::atexit(onExitDump) == 0, "atexit failed");
        g_exiting->data = 0x0000000cu; // enables $write and hrc_obs_a (which must NOT fire after $finish/$fatal!)
        g_exiting->done_finish = (mode == "finish") ? 1 : 0;
        g_exiting->done_fatal  = (mode == "fatal")  ? 1 : 0;
        g_exiting->clk = 1;
        g_exiting->eval();
        return 99; // should have terminated via $finish/$fatal
    }

    model->configure_waveform(true, "trace.fst");

    // 128 cycles covering reset, cancelling writes, colliding SRAM writes,
    // guard_en quiet/burst toggling, aux clock, snapshot/restore, backdoor read.
    for (unsigned i = 0; i < 128; ++i) {
        model->reset       = (i == 0) ? 1 : 0;
        model->restore_en  = (i % 4 == 2) ? 1 : 0; // T1: cancel multi-writer masked scalars every 4th cycle
        model->guard_en    = ((i / 6) % 2 == 1) ? 1 : 0; // T8: toggle quiet vs burst guard-group phases
        model->gate        = (i >> 2) & 1;
        model->done_finish = 0;
        model->done_fatal  = 0;

        // Low phase (negedge clk + transparent latch)
        model->clk = 0;
        model->aux = 0;
        model->eval();
        if (i <= 24) model->dump_waveform(4 * i);

        // Drive new inputs on low phase (incl. colliding SRAM indices on data[7]=1, data[8]=1)
        std::uint32_t d = (i + 1u) * 0x9e3779b1u ^ (i * 0x85ebca6bu);
        if (i % 3 == 0) d |= (1u << 7) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11); // force 3-port collision!
        if (i % 4 == 2) d |= (1u << 0) | (1u << 1) | (1u << 4) | (1u << 5); // force masked writes before cancel!
        model->data = d;
        model->eval();
        if (i <= 24) model->dump_waveform(4 * i + 1);

        // Rising edge
        model->clk = 1;
        model->eval();
        if (i <= 24) model->dump_waveform(4 * i + 2);

        // Secondary aux edge on alternating cycles
        if (i % 2 == 1) {
            model->aux = 1;
            model->eval();
        }
        if (i <= 24) model->dump_waveform(4 * i + 3);

        // T7: Backdoor read check
        std::uint64_t readCounter[]{0};
        require(model->backdoor_read_logic(counterId, readCounter) == Status::ok, "backdoor_read failed");
        require(readCounter[0] == model->counter, "backdoor counter mismatch");

        std::printf(
            "c=%u cnt=%u mc=%08x w0=%08x l=%u r=%u div=%u smp=%u sr=%08x loc=%08x rem=%08x grd=%08x tc=%08x fl=%08x\n",
            i, model->counter, model->masked_cancel,
            static_cast<std::uint32_t>(model->wide_cancel),
            model->left, model->right, model->divided, model->sampled,
            model->sram_xor, model->local_obs, model->remote_sum, model->guard_sum,
            model->top_check, model->falling);

        // T7: Snapshot & restore right AFTER an active exported state update + pull!
        if (i == 24) {
            model->configure_waveform(false);
            std::vector<unsigned char> image;
            model->save_snapshot([&](void* p, std::size_t size) {
                auto* b = static_cast<unsigned char*>(p);
                image.insert(image.end(), b, b + size);
            });
            model.reset();
            model = std::make_unique<GrhSIM_top>();
            model->init();
            std::size_t pos = 0;
            model->load_snapshot([&](void* p, std::size_t size) {
                require(pos + size <= image.size(), "snapshot underflow");
                std::memcpy(p, image.data() + pos, size);
                pos += size;
            });
            require(pos == image.size(), "snapshot size mismatch");
            // Re-verify backdoor immediately after snapshot load
            std::uint64_t afterLoad[]{0};
            require(model->backdoor_read_logic(counterId, afterLoad) == Status::ok, "post-load backdoor failed");
            require(afterLoad[0] == readCounter[0], "post-load counter mismatch");
        }
    }

    // Final canonical state dump for bit-exact T2 comparison vs 1T golden
    std::FILE* df = std::fopen("final_state.txt", "w");
    require(df != nullptr, "cannot open final_state.txt");
    model->dumpState(df);
    std::fclose(df);

    std::printf("dpi_count=%zu\n", g_dpi_trace.size());
    return 0;
}
)CPP";

// ============================================================================
// Suite B (Test 6):
//   Empty island participation, parked worker wakeups (6ms sleep),
//   exception propagation mid-Phase-1 without barrier deadlock,
//   and 600-cycle rapid epoch rollover under Clang-22 TSan.
// ============================================================================
constexpr std::string_view kBarrierStressSv = R"SV(
import "DPI-C" function void hrc_maybe_throw(input int unsigned boom, input int unsigned x);

module top(
    input  logic        clk,
    input  logic        reset,
    input  logic        active_a,
    input  logic        active_b,
    input  logic        boom,
    input  logic [31:0] data,
    output logic [31:0] sum_a,
    output logic [31:0] sum_b
);
    // Cluster A: 32 independent flops enabled ONLY by active_a
    logic [31:0] bank_a [0:31];
    for (genvar i = 0; i < 32; i++) begin : ca
        always @(posedge clk) begin
            if (reset)
                bank_a[i] <= i;
            else if (active_a)
                bank_a[i] <= bank_a[i] + data + i;
        end
    end

    // Cluster B: 32 independent flops enabled ONLY by active_b (0 work when active_b=0 -> empty island!)
    logic [31:0] bank_b [0:31];
    for (genvar j = 0; j < 32; j++) begin : cb
        always @(posedge clk) begin
            if (reset)
                bank_b[j] <= 32'h100 + j;
            else if (active_b)
                bank_b[j] <= bank_b[j] ^ (data + j) ^ bank_a[j];
        end
    end

    // Ordered DPI that throws std::runtime_error when boom=1
    always @(posedge clk) begin
        if (boom) hrc_maybe_throw(1, bank_a[0]);
    end

    assign sum_a = bank_a[0] ^ bank_a[1] ^ bank_a[2] ^ bank_a[3] ^ bank_a[4] ^ bank_a[5] ^ bank_a[6] ^ bank_a[7] ^
                   bank_a[8] ^ bank_a[9] ^ bank_a[10] ^ bank_a[11] ^ bank_a[12] ^ bank_a[13] ^ bank_a[14] ^ bank_a[15] ^
                   bank_a[16] ^ bank_a[17] ^ bank_a[18] ^ bank_a[19] ^ bank_a[20] ^ bank_a[21] ^ bank_a[22] ^ bank_a[23] ^
                   bank_a[24] ^ bank_a[25] ^ bank_a[26] ^ bank_a[27] ^ bank_a[28] ^ bank_a[29] ^ bank_a[30] ^ bank_a[31];
    assign sum_b = bank_b[0] ^ bank_b[1] ^ bank_b[2] ^ bank_b[3] ^ bank_b[4] ^ bank_b[5] ^ bank_b[6] ^ bank_b[7] ^
                   bank_b[8] ^ bank_b[9] ^ bank_b[10] ^ bank_b[11] ^ bank_b[12] ^ bank_b[13] ^ bank_b[14] ^ bank_b[15] ^
                   bank_b[16] ^ bank_b[17] ^ bank_b[18] ^ bank_b[19] ^ bank_b[20] ^ bank_b[21] ^ bank_b[22] ^ bank_b[23] ^
                   bank_b[24] ^ bank_b[25] ^ bank_b[26] ^ bank_b[27] ^ bank_b[28] ^ bank_b[29] ^ bank_b[30] ^ bank_b[31];
endmodule
)SV";

constexpr std::string_view kBarrierDriverCpp = R"CPP(
#include "grhsim_top.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

static void require(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}

extern "C" void hrc_maybe_throw(std::uint32_t boom, std::uint32_t x) {
    if (boom) throw std::runtime_error("intentional_dpi_throw_" + std::to_string(x));
}

int main() {
    auto model = std::make_unique<GrhSIM_top>();
    model->init();
    model->eval();

    // 1. Reset
    model->reset = 1;
    model->active_a = 1;
    model->active_b = 1;
    model->boom = 0;
    model->data = 0x12345678u;
    model->clk = 0;
    model->eval();
    model->clk = 1;
    model->eval();
    model->reset = 0;

    // 2. Empty-island stress: 64 cycles with active_a=1, active_b=0 (Island B idle!)
    //    then 64 cycles with active_a=0, active_b=1 (Island A idle!)
    //    then 32 cycles with BOTH idle!
    for (unsigned i = 0; i < 160; ++i) {
        model->active_a = (i < 64) ? 1 : 0;
        model->active_b = (i >= 64 && i < 128) ? 1 : 0;
        model->data = (i + 1u) * 0x26544357u;
        model->clk = 0;
        model->eval();
        model->clk = 1;
        model->eval();
        // 3. Parked-worker wakeup: sleep 6ms every 40 cycles so spin-wait parks threads to futex!
        if (i == 40 || i == 80 || i == 120) {
            std::this_thread::sleep_for(std::chrono::milliseconds(6));
        }
    }

    // 4. Rapid epoch rollover (> 600 back-to-back eval cycles with both islands active)
    model->active_a = 1;
    model->active_b = 1;
    for (unsigned i = 0; i < 640; ++i) {
        model->data = (i + 7u) * 0x45d9f3bu;
        model->clk = 0;
        model->eval();
        model->clk = 1;
        model->eval();
    }
    std::printf("steady sum_a=%08x sum_b=%08x\n", model->sum_a, model->sum_b);

    // 5. Exception safety + post-exception resume (Astra P0 #3: rollback must discard staged exports!):
    bool caught = false;
    try {
        model->clk = 0;
        model->eval();
        model->boom = 1;
        model->clk = 1;
        model->eval();
    } catch (const std::runtime_error& e) {
        caught = (std::string(e.what()).find("intentional_dpi_throw_") != std::string::npos);
    }
    require(caught, "expected DPI exception was not propagated");
    // Clear boom and resume with both islands disabled: no stale staged write may commit!
    model->boom = 0;
    model->active_a = 0;
    model->active_b = 0;
    model->data = 0x13579bdfu;
    model->clk = 0;
    model->eval();
    model->clk = 1;
    model->eval();
    std::printf("post_resume sum_a=%08x sum_b=%08x\n", model->sum_a, model->sum_b);
    std::puts("exception_caught=1");
    return 0;
}
)CPP";

// ============================================================================
// Suite C (Phase-8 Astra §9): Multi-word ChangeBank, stale summary clearing,
// concurrent same-byte rearm publishers, and 64-lane sender bit 63 (`1ULL<<63`).
// ============================================================================
constexpr const char* kBit63RearmSv = R"SV(
module top(
    input  logic        clk,
    input  logic        reset,
    input  logic        burst_all,
    input  logic        single_en,
    input  logic [7:0]  single_idx,
    input  logic [31:0] data,
    output logic [31:0] xor_a,
    output logic [31:0] xor_b,
    output logic [31:0] hist_xor
);
    // 192 independent 32-bit exported registers (multi-word ChangeBank + all 64 lanes active on 64T!)
    logic [31:0] bank [0:191];
    for (genvar i = 0; i < 192; i++) begin : g_bank
        always @(posedge clk) begin
            if (reset)
                bank[i] <= 32'h1000_0000 + i * 32'h0001_0003;
            else if (burst_all || (single_en && (single_idx == i[7:0])))
                bank[i] <= (bank[i] ^ data) + bank[(i + 67) % 192] + i;
        end
    end

    // 16 concurrent histogram/counter publishers waking shared receiver activity bytes
    logic [31:0] hcnt [0:15];
    logic [31:0] hobs [0:15];
    for (genvar k = 0; k < 16; k++) begin : g_hist
        always @(posedge clk) begin
            if (reset) begin
                hcnt[k] <= 32'd0;
                hobs[k] <= 32'd0;
            end else begin
                if (burst_all || (data[k] && single_en))
                    hcnt[k] <= hcnt[k] + 32'd1 + bank[(k * 11 + 3) % 192][3:0];
                hobs[k] <= hobs[k] ^ hcnt[k] ^ hcnt[(k + 5) % 16] ^ bank[(k * 13 + 7) % 192];
            end
        end
    end

    logic [31:0] xa, xb, hx;
    always_comb begin
        xa = 32'd0;
        xb = 32'd0;
        for (int i = 0; i < 96; ++i) xa = xa ^ bank[i];
        for (int i = 96; i < 192; ++i) xb = xb ^ bank[i];
        hx = 32'd0;
        for (int k = 0; k < 16; ++k) hx = hx ^ hobs[k];
    end
    assign xor_a = xa;
    assign xor_b = xb;
    assign hist_xor = hx;
endmodule
)SV";

constexpr const char* kBit63RearmDriverCpp = R"CPP(
#include "grhsim_top.hpp"

#include <cstdint>
#include <cstdio>
#include <memory>

int main() {
    auto model = std::make_unique<GrhSIM_top>();
    model->clk = 0;
    model->reset = 1;
    model->burst_all = 0;
    model->single_en = 0;
    model->single_idx = 0;
    model->data = 0;
    model->eval();
    for (int i = 0; i < 2; ++i) {
        model->clk = 1; model->eval();
        model->clk = 0; model->eval();
    }
    model->reset = 0;

    // Phase A (cycles 0..15): burst-dirty ALL 192 regs (all 64 sender lanes incl. bit 63 active!)
    // Phase B (cycles 16..31): completely quiet (stale summary / stale changed[] resurrection trap!)
    // Phase C (cycles 32..63): single-register surgical toggles across banks & lanes
    for (unsigned c = 0; c < 64; ++c) {
        model->burst_all = (c < 16) ? 1 : 0;
        model->single_en = (c >= 32) ? 1 : 0;
        model->single_idx = static_cast<std::uint8_t>((c * 7u) % 192u);
        model->data = 0x9e3779b9u * (c + 1u);
        model->clk = 1; model->eval();
        model->clk = 0; model->eval();
        if ((c & 3u) == 3u || c == 16 || c == 31 || c == 32) {
            std::printf("c=%u xa=%08x xb=%08x hx=%08x\n", c, model->xor_a, model->xor_b, model->hist_xor);
        }
    }
    return 0;
}
)CPP";

// ============================================================================
// Suite D (Phase-8 Astra §9): Non-canonical uint8_t DPI operands, odd widths
// crossing 8/32/64-bit boundaries (7/9/31/33/63/65/96/129b), OOO inherited
// local deps, recalibration, and mid-run snapshot save/restore.
// ============================================================================
constexpr const char* kNonCanonWidthsSv = R"SV(
(* grhsim_stateless *) import "DPI-C" function void hrc_noncanon_u8(input int unsigned sel, output byte unsigned out_b);

module top(
    input  logic         clk,
    input  logic         reset,
    input  logic [31:0]  data,
    output logic [6:0]   w7,
    output logic [8:0]   w9,
    output logic [30:0]  w31,
    output logic [32:0]  w33,
    output logic [62:0]  w63,
    output logic [64:0]  w65,
    output logic [126:0] w127,
    output logic [31:0]  pred_out,
    output logic [31:0]  chain_out
);
    // Non-canonical byte values returned by DPI (0x00, 0x01, 0x02, 0x55, 0xaa, 0xfe, 0xff)
    logic [15:0] pbits;
    logic [7:0]  nb0;
    logic [31:0] sp [0:15];
    for (genvar i = 0; i < 16; i++) begin : g_nc
        logic [7:0] nb;
        always_comb hrc_noncanon_u8(data + i, nb);
        assign pbits[i] = nb[0];
        if (i == 0) assign nb0 = nb;
        always @(posedge clk) begin
            if (reset) sp[i] <= 32'h000a_0000 + i;
            else if (nb[0]) sp[i] <= sp[i] + {24'd0, nb} + data;
        end
    end

    wire any_bit  = |pbits;
    wire all_bits = &pbits;
    wire is_zero  = (pbits == 16'd0);

    // Widths crossing 8/32/64-bit boundaries + cross-island reads
    always @(posedge clk) begin
        if (reset) begin
            w7   <= 7'h55;
            w9   <= 9'h1a5;
            w31  <= 31'h3fff_1234;
            w33  <= 33'h1_abcd_ef01;
            w63  <= 63'h5555_aaaa_1234_5678;
            w65  <= 65'h1_dead_beef_cafe_babe;
            w127 <= 127'h5234_5678_9abc_def0_fedc_ba98_7654_3210;
        end else begin
            if (any_bit)  w7  <= w7 + nb0[6:0];
            if (!is_zero) w9  <= {w9[7:0], w7[6]} ^ {2'b0, w7};
            w31  <= (w31 + {22'd0, w9}) ^ {data[30:0]};
            w33  <= w33 + {2'd0, w31} + {32'd0, all_bits};
            w63  <= (w63 ^ {30'd0, w33}) + {32'd0, sp[data[3:0]][30:0]};
            w65  <= (w65 << 1) ^ {2'd0, w63} ^ {64'd0, any_bit};
            w127 <= (w127 + {62'd0, w65}) ^ {w63[61:0], w65};
        end
    end

    // OOO inherited same-lane dependency chain + parallel side branches
    logic [31:0] ch0, ch1, ch2, ch3;
    always @(posedge clk) begin
        if (reset) begin
            ch0 <= 32'h1; ch1 <= 32'h2; ch2 <= 32'h3; ch3 <= 32'h4;
        end else begin
            ch0 <= ch0 + sp[0] + {1'b0, w31};
            ch1 <= (ch1 ^ ch0) + sp[5] + w33[31:0];
            ch2 <= (ch2 + ch1) ^ sp[10] ^ w65[31:0];
            ch3 <= (ch3 ^ ch2) + sp[15] + w127[31:0];
        end
    end

    logic [31:0] sp_xor;
    always_comb begin
        sp_xor = {29'd0, any_bit, all_bits, is_zero};
        for (int i = 0; i < 16; ++i) sp_xor = sp_xor ^ sp[i];
    end
    assign pred_out = sp_xor;
    assign chain_out = ch0 ^ ch1 ^ ch2 ^ ch3;
endmodule
)SV";

constexpr const char* kNonCanonWidthsDriverCpp = R"CPP(
#include "grhsim_top.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

extern "C" void hrc_noncanon_u8(std::uint32_t sel, std::uint8_t* out_b) {
    static constexpr std::uint8_t kTable[8] = {0x00, 0x01, 0x02, 0x55, 0xaa, 0xfe, 0xff, 0x80};
    *out_b = kTable[(sel ^ (sel >> 3) ^ (sel >> 7)) & 7u];
}

int main() {
    auto model = std::make_unique<GrhSIM_top>();
    model->clk = 0;
    model->reset = 1;
    model->data = 0;
    model->eval();
    for (int i = 0; i < 2; ++i) {
        model->clk = 1; model->eval();
        model->clk = 0; model->eval();
    }
    model->reset = 0;

    std::vector<std::uint8_t> snap;
    auto runCycle = [&](unsigned c) {
        model->data = 0x13579bdfu * (c + 1u);
        model->clk = 1; model->eval();
        model->clk = 0; model->eval();
    };

    for (unsigned c = 0; c < 80; ++c) runCycle(c);
    model->save_snapshot([&](void* ptr, std::size_t n) {
        const auto* b = static_cast<const std::uint8_t*>(ptr);
        snap.insert(snap.end(), b, b + n);
    });
    for (unsigned c = 80; c < 128; ++c) runCycle(c);
    const std::uint32_t expected_pred = model->pred_out;
    const std::uint32_t expected_chain = model->chain_out;

    // Restore snapshot at cycle 80 and replay cycles 80..127 -> must match bit-for-bit!
    auto restored = std::make_unique<GrhSIM_top>();
    std::size_t off = 0;
    restored->load_snapshot([&](void* ptr, std::size_t n) {
        std::memcpy(ptr, snap.data() + off, n);
        off += n;
    });
    for (unsigned c = 80; c < 128; ++c) {
        restored->data = 0x13579bdfu * (c + 1u);
        restored->clk = 1; restored->eval();
        restored->clk = 0; restored->eval();
    }
    if (restored->pred_out != expected_pred || restored->chain_out != expected_chain) {
        std::fprintf(stderr, "snapshot replay mismatch!\n");
        return 2;
    }
    // Continue to cycle 192 (recalibration + OOO stress)
    for (unsigned c = 128; c < 192; ++c) runCycle(c);
    std::printf("w7=%02x w9=%03x w31=%08x w33=%09llx w63=%016llx w65_lo=%016llx w127_lo=%016llx pred=%08x chain=%08x\n",
                unsigned(model->w7), unsigned(model->w9), unsigned(model->w31),
                static_cast<unsigned long long>(model->w33),
                static_cast<unsigned long long>(model->w63),
                static_cast<unsigned long long>(model->w65 & 0xffffffffffffffffULL),
                static_cast<unsigned long long>(model->w127 & 0xffffffffffffffffULL),
                model->pred_out, model->chain_out);
    return 0;
}
)CPP";

struct EmitConfig {
    std::string hierFlag = "-state-cut";
    bool strictHier = true;
    bool useEnvHier = false;
};

void emitDesign(
    const fs::path& svPath,
    const fs::path& outDir,
    int threads,
    int cacheGroups,
    const EmitConfig& cfg,
    bool verifyStructural,
    int hierIslands = 0) {
    if (hierIslands > 0) setenv("GRHSIM_HIER_ISLANDS", std::to_string(hierIslands).c_str(), 1);
    else unsetenv("GRHSIM_HIER_ISLANDS");
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::SystemVerilog, svPath, "test"});
    request.tops = {"top"};
    auto result = ingest::readSources(request);
    for (const auto& diagnostic : result.diagnostics)
        std::cerr << diagnostic.message << '\n';
    require(result.success(), "SV ingestion failed for " + svPath.string());

    auto& design = *result.design;
    SessionStore session;
    const auto run = [&](std::string_view name, std::initializer_list<std::string_view> args = {}) {
        std::string message;
        auto pass = transform::makePass(name, {args.begin(), args.size()}, message);
        require(bool(pass), "makePass(" + std::string(name) + "): " + message);
        PassManager manager(PassManagerOptions{.session = &session});
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        const auto status = manager.run(design, diagnostics);
        for (const auto& entry : diagnostics.messages())
            message += entry.message + "\n";
        require(status.success, std::string(name) + " failed: " + message);
    };

    run("hier-flatten", {"-sym-protect=stateful"});
    for (auto step : {"two-state", "import", "normalize", "fold", "share", "cheapen", "state"})
        run(std::string("grhsim-simplify-") + step);
    run("grhsim-partition-decode");
    run("grhsim-simplify-verify");

    const auto countArg = "-sim-threads=" + std::to_string(threads);
    const auto groupArg = "-cache-groups=" + std::to_string(cacheGroups);
    // -capacity=1 forces split physical-byte MTask boundaries (Test 8)
    run("grhsim-partition-cones",
        {"-in-memory", "-partition-mode=event-two-layer", "-capacity=1", countArg, groupArg, "-threads-dpi=all"});
    run("grhsim-partition-coarsen", {"-in-memory"});

    if (threads > 1 && !cfg.useEnvHier && !cfg.hierFlag.empty()) {
        run("grhsim-partition-merge", {"-in-memory", "-same-activity", "-exact-wake-sources", cfg.hierFlag});
    } else {
        run("grhsim-partition-merge", {"-in-memory", "-same-activity", "-exact-wake-sources"});
    }
    run("grhsim-partition-verify-events", {"-in-memory"});

    if (verifyStructural && threads > 1) {
        const auto schedule = requireSessionValue<partition::SessionSchedule>(
                                  &session, partition::scheduleSessionKey(*design.findGraph("top")))
                                  .schedule;
        if (cfg.strictHier) {
            require(bool(schedule.stateCut), "strictHier: silent fallback! schedule.stateCut is missing");
            const auto& cut = *schedule.stateCut;
            const int expectedIslands = (hierIslands > 0) ? hierIslands : cacheGroups;
            if (expectedIslands > 1) {
                require(cut.hierarchical, "strictHier: StateCut::hierarchical must be true for I > 1");
                require(cut.islandCount == static_cast<std::uint32_t>(expectedIslands),
                        "strictHier: wrong islandCount");
                require(cut.lanesPerIsland == static_cast<std::uint32_t>(threads / expectedIslands),
                        "strictHier: wrong lanesPerIsland");
                require(cut.transferWorkerCount() == static_cast<std::size_t>(threads),
                        "strictHier: transferWorkerCount must equal total threads (I*B)");
                require(cut.islandTaskBegin.size() == cut.islandCount &&
                            cut.islandTaskEnd.size() == cut.islandCount,
                        "strictHier: missing islandTaskBegin/End ranges");
                require(cut.commitOwner.size() == schedule.states.size() &&
                            cut.commitKind.size() == schedule.states.size(),
                        "strictHier: missing commitOwner/commitKind manifests");
                for (std::size_t s = 0; s < schedule.states.size(); ++s) {
                    if (cut.exported[s]) {
                        require(cut.commitOwner[s] < static_cast<std::uint32_t>(threads),
                                "strictHier: invalid exported commitOwner lane");
                        require(cut.commitKind[s] == partition::CommitKind::ExportScalar ||
                                    cut.commitKind[s] == partition::CommitKind::ExportArray,
                                "strictHier: exported state must have ExportScalar/ExportArray CommitKind");
                    }
                }
                // Verify zero cross-island combinational boundaries (Astra §9 M7.0 invariant)
                for (const auto& wire : schedule.boundaries) {
                    if (wire.producer != partition::noNode) {
                        for (auto user : wire.consumers) {
                            require(cut.islandOfNode.at(wire.producer) == cut.islandOfNode.at(user),
                                    "strictHier: cross-island combinational boundary found!");
                        }
                    }
                }
                // Verify intra-island MTasks have 0 cross-island waits
                require(bool(schedule.mtasks), "strictHier: missing island MTask DAGs");
                const auto& tasks = schedule.mtasks->tasks;
                for (std::uint32_t c = 0; c < cut.islandCount; ++c) {
                    const std::uint32_t laneBegin = c * cut.lanesPerIsland;
                    const std::uint32_t laneEnd = laneBegin + cut.lanesPerIsland;
                    for (std::uint32_t tid = cut.islandTaskBegin[c]; tid < cut.islandTaskEnd[c]; ++tid) {
                        require(tasks[tid].homeIsland == c, "strictHier: task homeIsland mismatch");
                        require(tasks[tid].homeCcd == cut.physicalCcdOfIsland(c),
                                "strictHier: task homeCcd mismatch vs physicalCcdOfIsland");
                        require(tasks[tid].thread >= laneBegin && tasks[tid].thread < laneEnd,
                                "strictHier: task thread outside island lane range!");
                        for (const auto& dep : tasks[tid].waits) {
                            require(dep.thread >= laneBegin && dep.thread < laneEnd,
                                    "strictHier: cross-island MTask wait found!");
                        }
                    }
                }
            }
        }
    }

    const auto dynamic = "-dynamic-counts=0";
    run("grhsim-partition-local");
    run("grhsim-partition-shape",
        {"-dispatch=gsim-byte", "-max-function-ops=2", "-elide-perf-counters=1", "-backdoor=1", dynamic});
    run("grhsim-partition-verify-plan");
    run("grhsim-partition-skeleton",
        {"-dispatch=gsim-byte", "-max-function-ops=2", "-elide-perf-counters=1", dynamic});
    run("grhsim-emit", {"-output=" + outDir.string(), "-backdoor=1", dynamic});

    const int expectedIslandsCheck = (hierIslands > 0) ? hierIslands : cacheGroups;
    if (cfg.strictHier && threads > 1 && expectedIslandsCheck > 1) {
        const auto header = readFile(outDir / "grhsim_top_internal.hpp");
        require(header.find("HierStateCutPlan") != header.npos ||
                header.find("StateCutPlan") != header.npos,
                "strictHier: emitted header missing StateCutPlan / HierStateCutPlan (silent fallback!)");
    }
    unsetenv("GRHSIM_HIER_ISLANDS");
}

struct TsanToolchain {
    std::string cxx;
    std::string baseFlags;
    std::string tsanFlags;
};

const TsanToolchain& detectTsanToolchain(const fs::path& scratchDir) {
    static std::optional<TsanToolchain> cached;
    if (cached) return *cached;

    fs::create_directories(scratchDir);
    const fs::path probeSrc = scratchDir / "tsan_probe.cpp";
    const fs::path probeBin = scratchDir / "tsan_probe";
    writeFile(
        probeSrc,
        "#include <atomic>\n#include <cstring>\n#include <thread>\n"
        "int main(){unsigned _BitInt(96) u=1;char a[16],b[16];std::memset(a,1,16);"
        "std::memcpy(b,a,16);std::memmove(a,b,16);std::atomic<int> x{0};"
        "std::thread t([&]{x.store(a[0]+(int)u);});t.join();return x.load()!=2;}\n");

    std::vector<TsanToolchain> candidates;
#ifdef WOLVRIX_CXX
    if (std::string(WOLVRIX_CXX).size() > 0 && fs::exists(WOLVRIX_CXX)) {
        candidates.push_back({WOLVRIX_CXX, "", "-fsanitize=thread -O1 -g"});
    }
#endif
    candidates.push_back({"clang++", "", "-fsanitize=thread -O1 -g"});
    if (fs::exists("/usr/bin/clang++")) {
        candidates.push_back({"/usr/bin/clang++", "", "-fsanitize=thread -O1 -g"});
        candidates.push_back({
            "/usr/bin/clang++",
            "--gcc-toolchain=/usr -I/usr/include/c++/11 -I/usr/include/x86_64-linux-gnu/c++/11 "
            "-L/usr/lib/gcc/x86_64-linux-gnu/11",
            "-fsanitize=thread -O1 -g"});
    }

    for (const auto& c : candidates) {
        const std::string cmd =
            "\"" + c.cxx + "\" -std=c++20 " + c.baseFlags + " " + c.tsanFlags + " \"" +
            probeSrc.string() + "\" -o \"" + probeBin.string() +
            "\" > /dev/null 2>&1 && \"" + probeBin.string() + "\" > /dev/null 2>&1";
        if (std::system(cmd.c_str()) == 0) {
            cached = c;
            return *cached;
        }
    }
    throw std::runtime_error("unable to find a C++20 + _BitInt + TSan capable clang++");
}

void buildAndRun(
    const fs::path& dir,
    const fs::path& driverPath,
    int threads,
    const std::string& extraTarget,
    bool expectNonZero = false) {
    const auto& tc = detectTsanToolchain(dir.parent_path());
    if (!fs::exists(dir / "runner")) {
        const fs::path mkPath = dir / "check.mk";
        std::ofstream mk(mkPath);
        mk << "include Makefile\n"
           << "CPPFLAGS += -I" WOLVRIX_MT_FST_INCLUDE " -I.\n"
           << "CXXFLAGS += " << tc.baseFlags << " " << (threads > 1 ? tc.tsanFlags : "-O1") << "\n"
           << "runner: $(ARCHIVE)\n"
           << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) " << driverPath.string()
           << " $(ARCHIVE) " WOLVRIX_MT_FST_LIBRARY " -lz -o runner\n";
        mk.close();

        const std::string buildCmd =
            "make -C \"" + dir.string() + "\" -f check.mk -j8 CXX=\"" + tc.cxx + "\" runner > \"" +
            (dir / "build.log").string() + "\" 2>&1";
        if (std::system(buildCmd.c_str()) != 0) {
            throw std::runtime_error("build failed in " + dir.string() + ":\n" + readFile(dir / "build.log"));
        }
    }

    const std::string runCmd =
        "cd \"" + dir.string() + "\" && TSAN_OPTIONS=halt_on_error=1 ./runner " + extraTarget +
        " > \"" + (dir / ("out_" + (extraTarget.empty() ? "normal" : extraTarget) + ".txt")).string() + "\" 2>&1";
    const int rc = std::system(runCmd.c_str());
    if (expectNonZero) {
        require(rc != 0, "expected non-zero exit for mode=" + extraTarget + " in " + dir.string());
    } else if (rc != 0) {
        const auto outPath = dir / ("out_" + (extraTarget.empty() ? "normal" : extraTarget) + ".txt");
        throw std::runtime_error("run failed (" + extraTarget + ") in " + dir.string() + ":\n" + readFile(outPath));
    }
}

void runCoreSuite(const fs::path& root, const EmitConfig& cfg, bool includeC4) {
    const fs::path svPath = root / "core_suite.sv";
    const fs::path drvPath = root / "core_driver.cpp";
    writeFile(svPath, kCoreSuiteSv);
    writeFile(drvPath, kCoreDriverCpp);

    // 1T Golden Reference
    const fs::path goldenDir = root / "core_1t";
    fs::create_directories(goldenDir);
    emitDesign(svPath, goldenDir, 1, 1, cfg, false);
    buildAndRun(goldenDir, drvPath, 1, "");
    buildAndRun(goldenDir, drvPath, 1, "finish");
    buildAndRun(goldenDir, drvPath, 1, "fatal", /*expectNonZero=*/true);

    const std::string goldenOut = readFile(goldenDir / "out_normal.txt");
    const std::string goldenFinalState = readFile(goldenDir / "final_state.txt");
    const std::string goldenFinishState = readFile(goldenDir / "finish.txt");
    const std::string goldenFatalState = readFile(goldenDir / "fatal.txt");
    const std::string goldenFatalOut = readFile(goldenDir / "out_fatal.txt");

    require(goldenOut.find("obs_a ") != std::string::npos, "missing obs_a DPI call in 1T golden");
    require(goldenOut.find("obs_b ") != std::string::npos, "missing obs_b DPI call in 1T golden");
    require(goldenOut.find("rlane 0 ") != std::string::npos, "missing rlane display in 1T golden");
    require(goldenFatalOut.find("hrc_fatal ") != std::string::npos, "missing $fatal message in 1T golden");
    require(goldenFatalOut.find("post_term ") == std::string::npos, "post_term fired after $fatal in 1T golden!");
    require(fs::file_size(goldenDir / "trace.fst") > 0, "empty waveform in 1T golden");

    std::vector<std::pair<int, int>> configs = {
        {4, 2},   // C=2, 2 cores/CCD (fast TSan stress)
        {8, 2},   // C=2, 4 cores/CCD
        {16, 2},  // C=2, 8 cores/CCD (exact M7.1 target topology!)
    };
    if (includeC4) {
        configs.push_back({16, 4}); // C=4, 4 cores/CCD (M7.2 preview)
    }

    for (auto [threads, groups] : configs) {
        const std::string label = "core_" + std::to_string(threads) + "t_c" + std::to_string(groups);
        const fs::path dir = root / label;
        fs::create_directories(dir);
        emitDesign(svPath, dir, threads, groups, cfg, /*verifyStructural=*/true);

        // Normal 128-cycle run (T1, T2, T3, T4, T5, T7, T8) under Clang-22 TSan
        buildAndRun(dir, drvPath, threads, "");
        require(readFile(dir / "out_normal.txt") == goldenOut, label + ": stdout/DPI trace mismatch vs 1T golden!");
        require(readFile(dir / "final_state.txt") == goldenFinalState, label + ": final canonical state mismatch vs 1T golden!");
        require(fs::file_size(dir / "trace.fst") > 0, label + ": empty waveform!");

        // T4: $finish pre-commit state check under TSan
        buildAndRun(dir, drvPath, threads, "finish");
        const std::string finishOut = readFile(dir / "out_finish.txt");
        require(finishOut.find("post_term ") == std::string::npos, label + ": post_term fired after $finish!");
        require(finishOut == readFile(goldenDir / "out_finish.txt"), label + ": $finish stdout mismatch vs 1T!");
        require(readFile(dir / "finish.txt") == goldenFinishState, label + ": $finish pre-commit state mismatch vs 1T!");

        // T4: $fatal pre-commit state & non-zero exit check under TSan
        buildAndRun(dir, drvPath, threads, "fatal", /*expectNonZero=*/true);
        const std::string fatalOut = readFile(dir / "out_fatal.txt");
        require(fatalOut.find("hrc_fatal ") != std::string::npos, label + ": missing $fatal message!");
        require(fatalOut.find("post_term ") == std::string::npos, label + ": post_term fired after $fatal!");
        require(fatalOut == goldenFatalOut, label + ": $fatal stdout mismatch vs 1T!");
        require(readFile(dir / "fatal.txt") == goldenFatalState, label + ": $fatal pre-commit state mismatch vs 1T!");

        std::cerr << "[PASS] CoreSuite (T1,T2,T3,T4,T5,T7,T8) " << label << " (TSan 0-race + bit-exact vs 1T)\n";
    }
}

void runBarrierStressSuite(const fs::path& root, const EmitConfig& cfg) {
    const fs::path svPath = root / "barrier_stress.sv";
    const fs::path drvPath = root / "barrier_driver.cpp";
    writeFile(svPath, kBarrierStressSv);
    writeFile(drvPath, kBarrierDriverCpp);

    const fs::path goldenDir = root / "barrier_1t";
    fs::create_directories(goldenDir);
    emitDesign(svPath, goldenDir, 1, 1, cfg, false);
    buildAndRun(goldenDir, drvPath, 1, "");
    const std::string goldenOut = readFile(goldenDir / "out_normal.txt");
    require(goldenOut.find("exception_caught=1") != std::string::npos, "1T barrier stress missed exception");

    for (auto [threads, groups] : std::vector<std::pair<int, int>>{{4, 2}, {16, 2}}) {
        const std::string label = "barrier_" + std::to_string(threads) + "t_c" + std::to_string(groups);
        const fs::path dir = root / label;
        fs::create_directories(dir);
        emitDesign(svPath, dir, threads, groups, cfg, /*verifyStructural=*/false);
        buildAndRun(dir, drvPath, threads, "");
        require(readFile(dir / "out_normal.txt") == goldenOut, label + ": barrier stress output mismatch vs 1T!");
        std::cerr << "[PASS] BarrierStress (T6: empty-island, parked-wake, exception, 640-epoch) " << label << " (TSan 0-race)\n";
    }
}

void runP8Bit63RearmSuite(const fs::path& root, const EmitConfig& cfg, bool testGeom) {
    const fs::path svPath = root / "p8_bit63_rearm.sv";
    const fs::path drvPath = root / "p8_bit63_driver.cpp";
    writeFile(svPath, kBit63RearmSv);
    writeFile(drvPath, kBit63RearmDriverCpp);

    const fs::path goldenDir = root / "bit63_1t";
    fs::create_directories(goldenDir);
    emitDesign(svPath, goldenDir, 1, 1, cfg, false);
    buildAndRun(goldenDir, drvPath, 1, "");
    const std::string goldenOut = readFile(goldenDir / "out_normal.txt");
    require(goldenOut.find("c=63 ") != std::string::npos, "bit63 1T golden missing c=63");

    struct Topo { int threads; int groups; int islands; const char* tag; };
    std::vector<Topo> topos = {
        {4, 2, 0, "4t_c2"},
        {64, 8, 0, "64t_c8_bit63"},
    };
    if (testGeom) {
        topos.push_back({8, 1, 2, "8t_p1_i2_2x4"});
        topos.push_back({64, 8, 16, "64t_p8_i16_16x4"});
    }
    for (const auto& t : topos) {
        const fs::path dir = root / (std::string("bit63_") + t.tag);
        fs::create_directories(dir);
        emitDesign(svPath, dir, t.threads, t.groups, cfg, /*verifyStructural=*/true, t.islands);
        buildAndRun(dir, drvPath, t.threads, "");
        require(readFile(dir / "out_normal.txt") == goldenOut,
                std::string("bit63_") + t.tag + ": output mismatch vs 1T golden!");
        std::cerr << "[PASS] P8-Bit63Rearm (multi-word bank, stale clear, same-byte rearm, bit63) "
                  << t.tag << " (TSan 0-race + bit-exact vs 1T)\n";
    }
}

void runP8NonCanonWidthsSuite(const fs::path& root, const EmitConfig& cfg, bool testGeom) {
    const fs::path svPath = root / "p8_noncanon_widths.sv";
    const fs::path drvPath = root / "p8_noncanon_driver.cpp";
    writeFile(svPath, kNonCanonWidthsSv);
    writeFile(drvPath, kNonCanonWidthsDriverCpp);

    const fs::path goldenDir = root / "noncanon_1t";
    fs::create_directories(goldenDir);
    emitDesign(svPath, goldenDir, 1, 1, cfg, false);
    buildAndRun(goldenDir, drvPath, 1, "");
    const std::string goldenOut = readFile(goldenDir / "out_normal.txt");
    require(goldenOut.find("w127_lo=") != std::string::npos, "noncanon 1T golden missing w127_lo");

    struct Topo { int threads; int groups; int islands; const char* tag; };
    std::vector<Topo> topos = {
        {4, 2, 0, "4t_c2"},
        {8, 2, 0, "8t_c2"},
    };
    if (testGeom) {
        topos.push_back({8, 1, 2, "8t_p1_i2_2x4"});
    }
    for (const auto& t : topos) {
        const fs::path dir = root / (std::string("noncanon_") + t.tag);
        fs::create_directories(dir);
        emitDesign(svPath, dir, t.threads, t.groups, cfg, /*verifyStructural=*/true, t.islands);
        buildAndRun(dir, drvPath, t.threads, "");
        require(readFile(dir / "out_normal.txt") == goldenOut,
                std::string("noncanon_") + t.tag + ": output mismatch vs 1T golden!");
        std::cerr << "[PASS] P8-NonCanonWidths (noncanon u8, 7..129b widths, OOO, snap restore) "
                  << t.tag << " (TSan 0-race + bit-exact vs 1T)\n";
    }
}

void runSenderMask256UnitTest(const fs::path& root) {
    // Dedicated >64T 4-word SenderMask verification (bits 0, 63, 64, 127, 128, 191, 192, 255)
    // using the generated runtime header directly (no 256 physical cores required!).
    const fs::path dir = root / "sendermask_256t";
    fs::create_directories(dir);
    const fs::path src = dir / "test_sendermask.cpp";
    const fs::path bin = dir / "test_sendermask";
    // Grab runtime header from an already-emitted directory in `root`
    fs::path rtHdr;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file() && entry.path().filename().string().ends_with("_runtime.hpp")) {
            rtHdr = entry.path();
            break;
        }
    }
    require(!rtHdr.empty(), "missing emitted *_runtime.hpp for SenderMask 256T test");
    std::string hdrText = readFile(rtHdr);
    const std::string needle = "#define GRHSIM_SIM_THREADS ";
    const auto pos = hdrText.find(needle);
    require(pos != std::string::npos, "missing GRHSIM_SIM_THREADS define in runtime header");
    const auto eol = hdrText.find('\n', pos);
    hdrText.replace(pos, eol - pos, "#define GRHSIM_SIM_THREADS 256");
    writeFile(dir / "rt256.hpp", hdrText);

    writeFile(src, R"CPP(
#include "rt256.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <vector>

int main() {
    static_assert(sizeof(grh_runtime::SenderMask) == 32, "256T SenderMask must be 4 x uint64_t");
    using M = grh_runtime::SenderMask;
    M a{};
    assert(!static_cast<bool>(a));
    assert(grh_runtime::senderMaskPopcount(a) == 0);
    const std::vector<unsigned> testBits = {0U, 1U, 63U, 64U, 65U, 127U, 128U, 191U, 192U, 254U, 255U};
    for (unsigned b : testBits) a.set(b);
    assert(static_cast<bool>(a));
    assert(grh_runtime::senderMaskPopcount(a) == 11);
    for (unsigned b : testBits) assert(a.test(b));
    assert(!a.test(2U) && !a.test(129U) && !a.test(253U));

    M b{};
    b.set(64U);
    b.set(255U);
    M inter = a & b;
    assert(grh_runtime::senderMaskPopcount(inter) == 2);
    assert(inter.test(64U) && inter.test(255U) && !inter.test(0U));

    M merged{};
    merged |= a;
    merged |= b;
    assert(grh_runtime::senderMaskPopcount(merged) == 11);

    // Verify ascending expansion (ringShift = 0)
    std::uint8_t list0[256]{};
    const unsigned n0 = grh_runtime::expandSenderMask(a, 0U, list0);
    assert(n0 == testBits.size());
    for (unsigned i = 0; i < n0; ++i) assert(list0[i] == testBits[i]);

    // Verify ring-staggered expansion (ringShift = 130 -> word 2 bitShift 2) visits every set bit once
    std::uint8_t listR[256]{};
    const unsigned nR = grh_runtime::expandSenderMask(a, 130U, listR);
    assert(nR == testBits.size());
    assert(listR[0] == 191U);
    assert(listR[1] == 128U);
    std::vector<unsigned> sorted(listR, listR + nR);
    std::sort(sorted.begin(), sorted.end());
    assert(sorted == testBits);
    std::puts("[PASS] SenderMask 256T boundary bits (0..255) & ring rotation verified!");
    return 0;
}
)CPP");
    const auto& tc = detectTsanToolchain(root);
    const std::string cmd = "\"" + tc.cxx + "\" -std=c++20 -O2 " + tc.baseFlags +
                            " -DWOLVRIX_GRHSIM_WAVEFORM=0 -I\"" + dir.string() +
                            "\" -I\"" WOLVRIX_MT_FST_INCLUDE "\" \"" + src.string() +
                            "\" -pthread -o \"" + bin.string() + "\"";
    require(std::system(cmd.c_str()) == 0, "SenderMask 256T test failed to compile");
    require(std::system(bin.string().c_str()) == 0, "SenderMask 256T test failed at runtime");
}

} // namespace

int main(int argc, char** argv) {
    try {
        EmitConfig cfg;
        bool includeC4 = false;
        bool testGeom = true;
        for (int i = 1; i < argc; ++i) {
            std::string_view arg(argv[i]);
            if (arg == "--strict-hier") cfg.strictHier = true;
            else if (arg == "--no-strict-hier") cfg.strictHier = false;
            else if (arg == "--c4") includeC4 = true;
            else if (arg == "--p8-geom") testGeom = true;
            else if (arg == "--no-p8-geom") testGeom = false;
            else if (arg == "--no-state-cut") { cfg.hierFlag.clear(); cfg.strictHier = false; }
            else if (arg.starts_with("--hier-flag=")) cfg.hierFlag = std::string(arg.substr(12));
        }

        unsetenv("WOLVRIX_GRHSIM_ACCUMULATE_BANK");
        setenv("WOLVRIX_GRHSIM_WAVEFORM", "1", 1);
        setenv("WOLVRIX_GRHSIM_SNAPSHOT", "1", 1);
        unsetenv("WOLVRIX_GRHSIM_NETS");
        if (!cfg.hierFlag.empty()) setenv("GRHSIM_HIER_REPCUT", "1", 1);
        else unsetenv("GRHSIM_HIER_REPCUT");

        const fs::path root =
            fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : WOLVRIX_MT_ARTIFACTS) / "grhsim-hier-repcut-exec";
        fs::remove_all(root);
        fs::create_directories(root);

        runCoreSuite(root, cfg, includeC4);
        runBarrierStressSuite(root, cfg);
        runP8Bit63RearmSuite(root, cfg, testGeom);
        runP8NonCanonWidthsSuite(root, cfg, testGeom);
        runSenderMask256UnitTest(root);
        std::cerr << "=== ALL PHASE-7/8 HIERARCHICAL REPCUT DIRECTED TESTS PASSED ===\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[FAIL] " << error.what() << '\n';
        return 1;
    }
}
