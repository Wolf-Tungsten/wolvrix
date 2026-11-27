# GRHSIM single-thread CPU emitter

`grhsim-cpu-st-cpp` consumes a flattened Wolvrix IR graph at
`commit-partitioned` and the current session's `CommitSchedule`.
[Simulation workflow](../grhsim.md) · [GRHSIM dialect](../grh/grhsim-dialect.md)

## Five-phase runtime

- Input samples public ports once and activates Compute readers of changed inputs.
- Event executes every round, samples detector inputs and publishes edge pulses.
- Compute visits active SuperNodes in topological order. It publishes values
  for downstream readers, write operands, and system-call arguments or results.
- Commit executes the blocks ordered by global priority. A block checks its
  edge list and batches checks of writer enables by bit word. The writer uses
  its pre-commit operands to update the target in place. Scalar change or a
  valid array write schedules another round and activates the target's readers.
- Output reads the converged graph for ports. It reports monitored values and
  executes queued strobes with final Compute boundary values.

For a top-level inout port `bus`, the caller writes `bus_in` before `eval()`
and reads `bus_out` and `bus_oe` after it returns. Input samples the incoming
value, while Output publishes the outgoing value and its drive enable.

`system_state_value` retains per-instance state for system calls. A non-pure
random call holds one result per eval. An initial task records execution for
the lifetime of that model initialization. Monitor registration and pending
requests use the same store. Live external calls retain graph effect order.

## Generated code and diagnostics

The emitter uses the graph's Compute order and resolves the per-block writers
from the session. `max-function-lines` (default 1024) bounds emitted functions,
including dispatchers. Locals shared across chunks use a private typed frame.
`max-tu-bytes` (default 1048576) controls translation-unit size. An
unsatisfiable code or artifact size limit fails before the replacement model
is published. `max-round` defaults to 100000.

Generated identifiers carry source declaration names and FIRRTL semantic value
names when available. Operation and value IDs keep the identifiers unique.
Every model includes named frame fields, source comments, `grhsim.txt`, and
`code-map.json`, which maps emitted names and functions back to graph IDs.

A FIRRTL printf with `grhsim.literalFormat` borrows the stored format literal.
The existing fire and call-condition guard encloses payload preparation and
the call. String operands and literal formats share the task formatter.

The readable graph lists Compute ownership and ordered Commit blocks. The
manifest exposes `compute_functions`, their operation membership, and phase
profiles. Optional execution counters map visits back to operation identities.
`commit-stats.json` reports block, writer and enable-word probe counts. With
`WOLVRIX_GRHSIM_PERF` enabled, `perf_counters().commitEnableWordSkips` counts
the probed segments skipped at runtime because all of their enables were clear.

## Types, arrays and external ABI

Scalar TwoState Logic `grh.mux` results up to 64 bits use
`numeric_select(condition, yes, no)`. Both data arguments are passed by value
after the existing sign extension, truncation and width cleanup. The helper
returns `__builtin_unpredictable(condition) ? yes : no`, allowing a conditional
move without making the operand loads conditional. Producers keep their original guards and evaluation order. This changes no
effect calls, writer sampling, publication or clock behavior. Real, String,
wide and shaped results retain their existing paths, as do bounds, division
and shift guards.

CPU execution requires explicit TwoState Logic. FourState types remain valid
in GRH and JSON, but are rejected by this emitter; use the explicit conversion
policy rather than expecting an implicit X/Z projection. Scalar Real/String
use `double`/`std::string`. Unsupported live ops or call signatures fail before
the candidate output replaces an existing model.

Logic width is total width and shape is outermost-first. Nested arrays retain
their leaf width/signedness. State reads, row copies, equal-width views and
mixed packed consumers use private access analysis with an explicit snapshot
when a writer can overlap its source. Dynamic state access checks every indexed
dimension; `sliceArray` retains its separate flattened-offset contract.

Private concat/replicate/mux assembly into shaped values may write the result's
leaves directly. A private wide TwoState constant supplies sliced literal leaf
patterns; adjacent equal patterns use one bounded loop, including explicit zero
writes when a frame is reused. Storage, boundary, output and saved scalar
consumers retain their materialized snapshots. Only operations whose complete
data-use set is covered by these plans are elided; a reverse-use worklist finds
the same coverage closure without repeated candidate scans. Source terminals
and mux controls remain live. Statically single-element copies and writes emit
one assignment while keeping the original guards and bookkeeping order.

Generated C++ requires little-endian Clang with `_BitInt`. Wide TwoState leaves
use native `unsigned _BitInt` expressions with logical-width masking. Existing
pointer/output-buffer strategies remain at DPI and task/helper boundaries;
wide operations do not introduce return-by-value array helper chains. InitSpec
drives constants, fills, readmem and seeded random initialization, including
reinitialization of already-used models. Runtime random currently supports
the no-argument scalar `$random` form up to 32 bits; other surviving system
functions are rejected.

## Optional native execution counts

`execution-counters=on` adds a diagnostic ABI. Its default is off; explicit
off and omission produce identical files. Python exposes
`execution_counters=False`, the reemit script has `--execution-counters`,
and `make reemit_grhsim` accepts `GRHSIM_REEMIT_EXECUTION_COUNTERS=1`.

The instrumented model exposes `dump_execution_counts(FILE*)`. A successful
`init()` resets counters; actual initialization operations after that reset
are included. `evals` counts eval calls, not hardware cycles or fixed-point
rounds. Sites identify native operation symbols, emission function labels and these
categories:

| Category | Counted action |
| --- | --- |
| operation | Visiting an emitted compute/read/task/call operation |
| effect | Actually executing a guarded DPI, task or random call |
| writer-commit | An enabled write with a valid target range |
| deferred-effect | Publishing one queued strobe or one pending monitor report |

View-only assign operations are listed separately as elided operations.
Function labels describe the emission context before final inlining/chunking
and can differ between function budgets. Cross-budget checks compare the
same graph and counts by operation/category; each model retains its own
complete source binding. Attribution uses the graph's operation ownership.

`execution-counter-graph.json` contains the exact selected top. The manifest
records sites and a consistency binding covering that snapshot, sites and
all generated C++/header files; the dump tag itself is normalized when
computing the binding. FNV1a64 is a consistency check, not cryptographic
authentication. The reader additionally records SHA256 evidence.

`scripts/grhsim_execution_counts.py` requires two distinct independent logs
with identical counts/evals. It checks graph/source/site binding, complete
executable coverage, row order, totals, end markers and uint64 bounds.
It rejects truncated, stale or mismatched evidence. Use the project Make
targets `test_grhsim_execution_counts` and `inspect_remove_grhsim_ir_execution`
to run these workflows.

Family/paired diagnostics optionally use these counts for native final-graph
writer data cones. They count shared operations once in the union, exclude
non-compute categories from compute pricing, and leave unavailable original
packed members unpriced. They never reuse legacy mapping IDs or claim
legacy dynamic normalization. Instrumented models are diagnostic candidates,
not runtime-performance candidates.
