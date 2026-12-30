#pragma once

#include <cstddef>
#include <cstdint>

namespace wolvrix::svvm {

// An optional --sv-lib may export extern "C" const Model* svvm_model_v1().
// All ports use the DUT's direction and a two-state, low-bit-aligned value.
// The simulator calls create once per elaborated instance, and eval only
// when the inputs have changed. Port storage belongs to the simulator.
// Each port occupies ceil(width / 64) consecutive uint64_t words in eval,
// least significant first. Unused bits in the final word are ignored.
struct ModelPort {
    const char* name;
    unsigned width;
    bool output;
};

struct Model {
    // Full elaborated instance path in --dut mode, module name otherwise.
    const char* module;
    const ModelPort* ports;
    std::size_t size;
    void* (*create)();
    void (*destroy)(void*);
    void (*eval)(void*, std::uint64_t*);
};

// A four-state library exports extern "C" const ModelV2* svvm_model_v2().
// Leave base.eval null. eval4 takes parallel aval and bval buffers in port
// order. Each port occupies ceil(width / 64) whole words, least significant
// first, with unused high bits ignored. A 65-bit port followed by a 1-bit
// port uses indices 0 and 1, then 2, in both buffers.
// The bit pairs for 0, 1, X and Z are 00, 10, 11 and 01 respectively.
struct ModelV2 {
    Model base;
    void (*eval4)(void*, std::uint64_t*, std::uint64_t*);
};

// A V2 library can additionally export extern "C" void svvm_model_randomize_initial_x(void*).
// With --initial-x-seed this runs once on each instance after time zero settles.
// The adapter sets its seed at creation. SVVM resamples the outputs after the call.
using RandomizeInitialX = void (*)(void*);

// Optional svvm_model_hdl_v1 hook. Return the width (1..64) on success,
// or zero for unknown or inaccessible paths. Null data queries existence.
using ModelHdl = unsigned (*)(void*, const char*, std::uint64_t* data, bool write);

// Optional svvm_model_xmr_v1. The index is local to the checked partition
// plan. Words use the Model port layout. Only retained state accepts deposits.
using ModelXmr = bool (*)(void*, std::size_t index, std::uint64_t* data, std::size_t words, bool write);

struct ModelDebug {
    void (*open)(void*, const char* path, int timescale);
    void (*dump)(void*, std::uint64_t time);
    void (*coverage)(void*, const char* path);
};

} // namespace wolvrix::svvm
