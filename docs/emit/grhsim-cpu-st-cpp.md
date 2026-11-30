# GRHSIM single-thread CPU emitter

`grhsim-cpu-st-cpp` consumes a flattened Wolvrix IR graph at
`commit-partitioned` and the current session's `CommitSchedule`.
[Simulation workflow](../grhsim.md) · [GRHSIM dialect](../grh/grhsim-dialect.md)

## Five-phase runtime

- Input samples public ports once. Changed inputs activate Compute readers and
  dirty the shadow partitions that read them as writer operands.
- Event executes every round, samples detector inputs and publishes edge pulses.
- Compute visits active SuperNodes in topological order. It loads and clears
  each active pending byte once. An activation within the current byte updates
  the local flags, and an activation in a later byte updates the model bitmap.
  Groups with external calls or string operations use the live byte so pending
  work remains visible if execution reenters or unwinds. With inlining, batch
  entry checks read the pending bytes owned by the batch. With separate
  SuperNode functions, batches skip empty groups of 64 pending bits before
  scanning their bytes. Cross-owner operand changes mark the consuming shadows
  directly, and an executing SuperNode dirties its own shadows.
- Commit visits blocks in global priority order. A clocked block checks its
  edge list and consumes dirty shadows, clearing each bit before executing its
  writers. Writers with the same enable share a check within a shadow.
  Writers read the round's pre-commit operands and update targets in place.
  A scalar change or valid array write dirties the other shadows of that
  target, activates its Compute readers, and schedules another round. A
  statically indexed array write skips readers with a provably disjoint index
  on any common dimension.
  Whole-array and dynamic writes use the array's full reader set. Compute
  owners with external effects also retain their existing wakeups. Latch
  blocks check their level-sensitive writers every round.
- Output reads the converged graph for ports. It reports monitored values and
  executes queued strobes with final Compute boundary values.

With compact boundaries, scalar state readers in Compute use the committed
state directly. Before the Commit blocks, the emitter refreshes the saved
operands of writers whose scalar source state was written in the previous
round. It publishes those changes to their shadows without scheduling the
state-read SuperNode. Initialization marks all shadow and sample bits.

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
Models include named frame fields and source comments. By default the emitter
also produces `grhsim.txt` and `code-map.json`, which map emitted names and
functions back to graph IDs. Set `inspection_artifacts=False` in Python to
omit these two exports during benchmark generation.

A FIRRTL printf with `grhsim.literalFormat` borrows the stored format literal.
The existing fire and call-condition guard encloses payload preparation and
the call. String operands and literal formats share the task formatter.

The readable graph lists Compute ownership and ordered Commit blocks. The
manifest exposes `compute_functions`, their operation membership, and phase
profiles. Optional execution counters map visits back to operation identities.
`commit-stats.json` reports block, writer, shadow and shared enable group
counts. With `WOLVRIX_GRHSIM_PERF` enabled, `commitShadowExecCount` counts
consumed shadows and `commitEnableWordSkips` counts skipped legacy bitmap
segments. The legacy bitmap is available when branchless publications are
disabled.

The emitter options `shadow-commit`, `inline-supernodes`,
`branchless-publications`, `private-mux-regions` and `compact-boundaries`
default to `on`. Each option accepts `off` independently. In the playground
Make workflows, pass the corresponding names in `GRHSIM_CPP_DISABLE`.

The single-clock emitter keeps complete NEXT storage for each written state.
Compute applies enabled writes in writer order, using NEXT for masked merges
and CUR for design state reads. A change in the final NEXT value schedules one
copy and sets the state's readers in `next_active_bits`. Each array shares one
change decision and one reader set across all its elements. Commit copies the
scheduled states to CUR and replaces the current activity bitmap in bulk.
Initialization and startup reset synchronize both stores.

The `dense-next-arrays` and `sparse-next-commit` options remain accepted for
compatibility. Single-clock generation always uses the activity handoff.
`commit-stats.json` reports the number of NEXT states and activity bytes.

`nested-private-mux-regions` allows a private scalar mux to move into the
enclosing mux arm that consumes it. The lookup stays within the Compute owner
and stops at shared values and published boundaries. A nested mux with an
existing private region keeps its own arm guards. The option defaults to
`off` and applies when `private-mux-regions` is enabled. In the playground,
pass `GRHSIM_CPP_ENABLE=nested-private-mux-regions`.

`sparse-commit-words` accepts comma-separated global dirty-word indices and
inclusive ranges such as `0,6,26-30`. The selected words can use increasing-bit
dispatch when the emitter proves a writer cannot dirty another shadow in that
word and the dispatcher fits the function budget. `commit-stats.json` reports
the words that used this path. In the playground, set
`GRHSIM_CPP_SPARSE_COMMIT_WORDS` to pass the selection.

`commit-dirty-hints` tells the compiler that the dirty probes for shadow
Commit blocks, words and individual shadows usually return false. A block
with an event guard tests the event before evaluating the hinted dirty
probe. The option defaults to `off` and applies when `shadow-commit` is
enabled. The manifest records `commit_dirty_hints` when the option applies.
In the playground, pass `GRHSIM_CPP_ENABLE=commit-dirty-hints`.

`sparse-compute-bytes` selects Compute pending bytes by index, inclusive range,
or `all`. The out-of-line dispatcher consumes selected bytes in increasing
set-bit order. It clears the current local bit before running the SuperNode so
forward activation in the same byte joins the remaining pending bits. Bytes
containing callbacks or string operations retain per-bit dispatch. The emitted
count is recorded as `sparse_compute_bytes` in `activation-stats.json`. In the
playground, set `GRHSIM_CPP_SPARSE_COMPUTE_BYTES` to pass the selection.

`guard-compute-batches` tests the three pending words of each full out-of-line
Compute batch before calling it. Each test runs in batch order so it sees bits
published by earlier batches in the current round. In the playground, pass
`GRHSIM_CPP_ENABLE=guard-compute-batches`.

`inline-compute-segment-bytes` sets an approximate source byte target for
inlined Compute segments. It requires `inline-supernodes`. Each segment
contains complete pending bytes and uses the byte and bit guards inside the
segment. The Compute dispatcher calls the segments in order. A value of zero
uses the default line budget. In the F38 playground workflow, set
`F38_INLINE_COMPUTE_SEGMENT_BYTES`.

`guard-inline-compute-words` adds a 64-bit pending check before each complete
group of eight bytes in an inline Compute segment. A nonempty group still tests
each byte in order, so later bytes see same-round activations from earlier
bytes. Each segment's trailing bytes retain their byte guards. The option
defaults to `off` and requires a positive `inline-compute-segment-bytes`.
The emitted guard count appears as `guarded_inline_compute_words` in
`activation-stats.json`.
In the playground, pass `GRHSIM_CPP_ENABLE=guard-inline-compute-words` along
with a positive `F38_INLINE_COMPUTE_SEGMENT_BYTES`.

`guard-write-arguments` moves private, pure two-state scalar argument
computations up to 64 bits inside an existing `$write` guard. It applies when
the Compute owner contains only one external effect and every use of the
moved values is inside that task's argument computation. The option defaults
to `off`. In the playground, pass `GRHSIM_CPP_ENABLE=guard-write-arguments`.

`split-sibling-marking` uses the emitted index of the current shadow's table
entry to split the large-table OR loop. It applies to tables of at least 400
words when the helper fits the function budget. In the playground, pass
`GRHSIM_CPP_ENABLE=split-sibling-marking`.

`restore-consumed-sibling-bit` applies to the generic sibling table loop.
It saves the current bit before publishing siblings and restores it before
returning. This moves the per-entry exclusion check out of the loop. The
number of tables using this path is recorded as `restored_sibling_states`
in `commit-stats.json`. In the playground, pass
`GRHSIM_CPP_ENABLE=restore-consumed-sibling-bit`.

`precise-scalar-shadows` marks eligible shadows when a writer's sampled
enable or payload changes. Eligibility requires plain two-state scalar
writers up to 64 bits in logic-only Compute owners with pure operations or
state reads. Initialization and sibling writes still publish dirty bits.
The existing publication strategy handles array writes, which can request
another round even when the stored value matches. This option uses compact
boundaries and branchless publications. Enable it in the playground with
`GRHSIM_CPP_ENABLE=precise-scalar-shadows`. The number of qualifying shadows
is recorded as `precise_scalar_shadows` in `commit-stats.json`.

## Types, arrays and external ABI

Scalar TwoState Logic `grh.mux` results up to 64 bits outside private
conditional regions use
`numeric_select(condition, yes, no)`. Both data arguments are passed by value
after the existing sign extension, truncation and width cleanup. The helper
returns `__builtin_unpredictable(condition) ? yes : no`, allowing a conditional
move without making the operand loads conditional. The emitter can instead
use conditional evaluation for private scalar arm computations. Values used
outside the arm, stored snapshots and operations with effects keep their
original evaluation points.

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
