# Explicit SVVM partition

The GRHSIM source launcher accepts one SystemVerilog file list for the testbench
and RTL. Specify the testbench top with `--top` and each DUT subtree with a
separate `--dut` argument. Use the full elaborated instance path, including the top
name, named generate blocks and indices. For example, `partition.dut` and
`partition.bench.active_lane[0].dut` select two independent specializations of
the same module. Quote paths containing square brackets in the shell.

## Running with GRHSIM

From a GRHSIM source checkout on Linux:

```sh
make py_install
make uvm_example UVM_CORE=/path/to/uvm-core
```

The example checks an 8-bit adder, including overflow. The source launcher
uses `build/wolvrix/bin/svvm` by default. Supply your own UVM Core tree. Use
`--svvm` or `SVVM_BIN` to override the executable, and `--uvm-core` or
`UVM_CORE` to select a library containing `src/uvm_pkg.sv`. If a file list
includes `uvm_pkg.sv`, put it before code that imports it.

DPI is enabled by default. GRHSIM includes `svdpi.h`; no other simulator
headers are required. Use `-DUVM_NO_DPI` to disable UVM DPI calls.
The DPI bridge passes scalar integers and pointers in native argument
registers and spills remaining arguments to a 16-byte aligned stack.
Packed vectors and output arguments use pointers. Floating-point arguments,
aggregates passed by value and packed vector returns are not supported.


After updating the slang patches, repeat the release installation above to
refresh the separate RTL frontend. The UVM launcher passes
`--allow-virtual-arg-name-mismatch` to both SVVM and RTL ingest. Renamed
virtual method arguments produce a warning. Argument count, type, direction
and default presence must still match. Standalone slang remains strict by
default.

Use `-f` for paths relative to the working directory and `-F` for paths
relative to the list. `-GNAME=VALUE` sets an integral top parameter. The
launcher uses single-unit compilation and a default timescale of 1 ns / 1 ps.
Pass runtime plusargs after the seed, for example
`build/uvm_example/simv --seed 17 +UVM_TESTNAME=adder_test`.
A replay file uses `--random-replay FILE`.

## How the boundary works

1. SVVM resolves each selected module in slang's elaborated hierarchy. Duplicate,
   overlapping, missing, interface and observer paths are errors. All descendants
   of a selected instance belong to the same GRHSIM model.
2. The launcher reads `partition.json` from a fresh build directory. Its
   `instances` array records each instance path, definition, resolved integral
   parameters, and ordered ports. A port records its original name, generated
   field, width, signedness and direction relative to the DUT.
   Fixed-size unpacked inputs and outputs get one entry per integral element,
   in declaration order at each dimension. For example,
   `input logic [7:0] a [4:3]` connected as `.a('{x, y})` maps `x` to
   `a[4]` and `y` to `a[3]`. The wrapper reconstructs the declared range
   with two eight-bit wires. Slang resolves named keys in input patterns.
   Whole arrays connect by position even when the bounds differ. For example,
   connecting `x [0:1][9:8]` to `a [4:3][-1:0]` maps `x[0][9]` to
   `a[4][-1]` and `x[1][8]` to `a[3][0]`. Outputs use the reverse mapping.
   In the V1 value buffer each element uses `ceil(width / 64)` consecutive
   words, least significant word first. For example, a 65-bit `a [4:3]`
   occupies words 0 and 1 for `a[4]`, then 2 and 3 for `a[3]`. A following
   one-bit port uses word 4. The port table still has three entries.
3. Each instance receives a new wrapper top and a generated adapter. For example,
   a port `data` of width 16 at position 2 becomes `svvmPort2[15:0]` in the
   wrapper and uses the low 16 bits of adapter slot 2. The wrapper instantiates
   the original module with the resolved values. Simple modport-only bodies use
   syntax-directed signal substitution. GRHSIM elaborates the wrapper as the
   only RTL root. The frontend still reads the common input list.
4. The build links each model into its own library exporting `svvm_model_v1`.
   The descriptor key is the full instance path in explicit mode. The legacy
   `--sv-lib` flow uses a module name when there are no explicit paths.
5. Once all models build, the launcher replaces `simv` atomically. This script
   uses the original working directory, source files, SVVM binary and generated
   libraries. On each launch, SVVM checks the plan and fingerprints of source and
   include buffers before loading the models. Rebuild after source, list, flags
   or toolchain changes. The script is tied to its build workspace.
6. SVVM owns simulation time. It interprets the remaining testbench hierarchy,
   calls each model on initialization and input changes, then schedules changed
   outputs through its NBA queue. Each model has separate state.

## Debug hooks

A model library may also export `extern "C" const ModelDebug* svvm_model_debug_v1()`
without changing its V1 or V2 model layout. SVVM calls the optional `open` hook
after binding all models, passing the FST path and the base-10 exponent of
one simulation tick in seconds. The matching `dump` hook receives the current
tick before time advances and once after final blocks. Neither hook evaluates
the DUT. Model destruction closes the writer. The optional `coverage` hook
writes the RTL counters at finish; SVVM separately reports testbench
covergroups. With no hooks, ordinary model evaluation is unchanged.

## Static cross-module references

The partition plan records an ordered `xmr` map per instance. Keys are
paths relative to the DUT and values are packed bit widths. For example,
`dut.u.state[7:4]` and `$root.tb.dut.u.state` share the same entry
`"u.state": 129` for a 129-bit declaration. SVVM visits the elaborated TB
and skips selected RTL bodies. It checks the plan again before binding.

The optional `svvm_model_xmr_v1` hook takes the instance, zero-based plan
index, word buffer, word count and write flag. It returns success and uses
the V1 port word layout. A 129-bit read fills three words, with bit 128
in the low bit of the third word. Only referenced signals get probe ports.
Retained registers use the live backdoor for immediate readback and
whole-register or slice deposits. Deposits request reevaluation. Other
probes read the last settled value. The two-state adapter rejects unknown
deposits, unpacked targets and writes to read-only probes. A clocked
property uses the preponed snapshot, including for previous-cycle reads.

## UVM register access

Pass `--backdoor-path partition_hdl.dut.state` for each register to expose.
Use `--run` to start simulation immediately after compilation.
The fixture in `grhsim-release/tests/uvm/partition_hdl.sv` checks that a
frontdoor write of 0x25 is readable through UVM, a deposit of 0xa7 changes
the output, and the next rising edge restores 0x25.

Only selected models get retention probes and an `svvm_model_hdl_v1` hook.
The launcher translates the original path to the generated register ID in
`backdoor-index.tsv`. In a simple modport wrapper the partition's `storage`
map also tracks direct references to scalar logic in portless, parameterless
children containing only uninitialized storage. For example, a parent write
to `extra.sour` and a probe of the same path use the same local register.
An unretained or ambiguous register fails the build. UVM HDL path checks,
reads and deposits accept an optional `$root.` prefix. Deposits request a
model reevaluation. This interface handles two-state integral registers up
to 64 bits. X/Z deposits fail. Arrays, force and release remain unsupported.

## Current limits

- Integral input and output ports. No inout, type parameters,
  X/Z parameter values or implicit width changes at the boundary. Two-state DUT
  inputs reject X/Z by default. `--x-input-zero` maps unknown bits to zero and
  warns once per affected port.
- Each unpacked dimension must be fixed-size. Dynamic arrays and queues
  cannot cross the boundary. Wide elements follow the same compiler
  `_BitInt` limits as ordinary GRHSIM ports. The generated adapter uses
  the little-endian, word-aligned representation of the public fields.
- Simple unparameterized modport-only DUTs with direct member access. A nested
  testbench module supports simple same-type signal aliases. The interpreter
  must support all remaining testbench behavior. There is no automatic DUT inference.
- The source launcher currently builds one model per selected instance. It
  does not deduplicate identical specializations. Repeated builds retain
  separate generation directories so earlier build artifacts remain inspectable.
