# Simulation on unified GRH

The production simulator uses the ordinary GRH Design, Graph, LogicalType,
operations, symbols and JSON format throughout. Simulation writes, events and
calls are extensions in the `grhsim` dialect. The single-thread C++ emitter is
`grhsim-cpu-st-cpp`. The independent simulation IR, its JSON loader, pass
registry, CPU mapping and Python model APIs have been removed.

## Pipeline

The playground's `scripts/grhsim_flow.py` owns the shared flow used by XS,
HDLBits, bugcases and checkpoint re-emission. The XS frontend first resolves
hierarchy, recovers aggregate reads/writes, normalizes writes, flattens,
eliminates combinational loops, verifies and simplifies ordinary GRH.
The simulation stages operate on the same Wolvrix IR design after the ordinary
GRH optimizations.

| Step | Result |
| --- | --- |
| `grh-to-grhsim` | Explicit edge detectors and same-named simulation writers and calls |
| `split-event-output` | Event and Output dependency cones, with surviving Compute owners |
| `activity-partition` | SemanticTree Nodes and event-gated write and call supernodes |
| `split-compute-nba` | Compute order with state reads before in-place writes and prioritized blocks for deferred writes in the session's `NbaSchedule` |
| `emit_grhsim_cpu_st_cpp` | C++ sources, header, Makefile and manifest |

See [GRHSIM transforms](transform/grhsim-transforms.md) for pass options.

## Python and checkpoints

Simulation uses an ordinary design session key. Load a completed graph and
rebuild its revision-local NBA schedule before emission.

```python
import wolvrix

with wolvrix.Session() as session:
    session.read_json_file("ptmp/model.json", out_design="design.main")
    session.run_pass("split-compute-nba", design="design.main", top="top")
    session.emit_grhsim_cpu_st_cpp(design="design.main", top=["top"],
                                  output="ptmp/model", max_function_lines=1024)
```

Use `make reemit_grhsim` to resume earlier checkpoints and emit. JSON preserves
ownership and the Activity partition order and edges. The session resolves
current graph IDs. Regenerate frozen legacy event models from the checkpoint
after `split-event-output`.
[Wolvrix IR JSON specification](grh/grh-json-spec.md)

## Execution and supported boundaries

Each eval captures inputs once, iterates Event → Compute → NBA while a state
change or valid array write requests another round, then publishes Output
once. A write or call supernode runs when its activity bit and event gate
are both set. A closed gate preserves the activity bit. Compute reads the
round-start state before applying in-place writes. NBA receives published
operands and applies writes whose event gates interleave or whose read order
would introduce a cycle. A state update activates its Compute readers and
other in-place writer supernodes for the same state. An executed edge-driven
call reactivates its supernode for the next edge. Monitor reports and strobe
requests use the converged boundary values in Output.
[Emitter specification](emit/grhsim-cpu-st-cpp.md)

| Area | Supported contract and rejection boundary |
| --- | --- |
| Logic types | GRH/JSON and transforms represent TwoState/FourState, signedness and multidimensional shape. The CPU emitter requires explicit TwoState Logic and rejects FourState rather than projecting it silently. `grh-to-grhsim` performs the selected projection. |
| Arrays | Width is total width; shape is outermost-first. `arrayCreate(a,b)` puts a at element 0/low bits, unlike `concat(a,b)`. Full, partial and dynamic access, masked/whole/fill writes and alias-safe snapshots follow the GRH contracts. Invalid shape, domain mismatch, overflowing geometry and unequal-width assign are rejected. |
| Host ABI | Little-endian Clang with `_BitInt` support; Logic up to 64 bits uses integer containers, wider leaves use native unsigned `_BitInt` with width masking. Arrays use caller-owned nested storage; ABI/helper boundaries use explicit buffers. Real/String are scalar `double`/`std::string`. |
| Calls and tasks | Guarded DPI input/output/inout and held results, original effect order, deferred monitor/strobe output, supported formatting/file tasks and finish/error behavior are executed. A live unsupported system function/task fails emission; runtime random supports the no-argument scalar `$random` form up to 32 bits with one held sample per eval. |
| Initialization | Constant/fill/readmem/random InitSpec, first eval and repeated init are covered. Unsupported timed initial behavior or invalid file/initialization contracts fail; this is not a full SystemVerilog time-wheel simulator. |
| Effects | One original call is retained; Event/Output consume held samples. The 18 frozen DPI differences approved during migration remain explicit exceptions, with no general exemption for changed arguments, triggers or results. |
| Partition/session | Each executable op has one complete owner; data/effect DAGs and writer order are checked. Wrong instance/top/revision or malformed owners reject reuse. |
| Function budgets | Every generated function includes scaffolding in the actual line budget. Locals crossing chunks use the source function's chunkFrame; changing the budget cannot change graph owners or writer ordering. An unsatisfiable budget fails before publishing output. |
| Observability | Declared FST values, phase/supernode profiles and optional native execution counters retain graph/source identity. Native counts price surviving final-graph operations; unavailable original packed members remain unpriced. |

## Standard Make workflows

Run these in the playground root. All build, test and installation work goes
through Make. Use fresh `ptmp/` directories for validation evidence.

```bash
make py_install
make test_wolvrix
make test_grhsim_cpu_st_cpp test_grhsim_execution_counts
make test_grhsim_flow test_remove_grhsim_ir_tooling
make run_all_hdlbits_grhsim_tests_report
make run_xs_bugcase_grhsim
make xs_grhsim_emu
make run_xs_grhsim_emu XS_SIM_MAX_CYCLE=100000
```

XS requires `preserve-aggregate=all`; the production build keeps
`-O3 -march=native -fno-strict-aliasing`, 24 jobs for migration acceptance,
and JSON roundtrip/schedule reconstruction. `xs_grhsim_emu` covers the complete
original SV → generated model → linked emu flow. Set `XS_GRHSIM_BUILD` to a
fresh `ptmp/` directory to retain the generation and build artifacts. The
100k run checks a cycle window with NEMU difftest.

`check_remove_grhsim_ir` audits current sources, retired trees, actual CMake
compile commands, core/binding symbols and optionally a generated model.
`REMOVE_GRHSIM_IR_AUDIT_MODEL` selects the latter. The current Make surface
uses the `grhsim` route directly; retired optimization options fail
explicitly, including when set to zero or an empty string.

The [implementation and performance record](../../pdocs/grhsim.md) links the
five-phase flow to its F38 validation and preserves earlier performance data.
The [migration archive](history/grhsim-ir/overview.md) describes the earlier
independent simulation IR.
