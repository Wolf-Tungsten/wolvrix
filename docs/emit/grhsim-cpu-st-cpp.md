# GRHSIM single-thread CPU emitter

`grhsim-cpu-st-cpp` consumes a flattened Wolvrix IR graph at
`nba-partitioned` and the current session's `NbaSchedule`.
[Simulation workflow](../grhsim.md) · [GRHSIM dialect](../grh/grhsim-dialect.md)

## Five-phase runtime

- Input samples public ports once and activates Compute readers when a value changes.
- Event samples every detector and computes the active edge gates for this round.
  The first `eval()` after initialization establishes the initial levels. A
  clock driven high on that call produces no rising edge. Drive low then high
  on separate calls for the first rising edge. A FIRRTL asynchronous reset
  marked `initialAsyncReset` may take effect during the first evaluation.
- Compute visits supernodes in dependency order. A combination supernode executes
  when active. A write or call supernode consumes its active bit when its gate
  opens. A closed event gate preserves the bit. Writers change state in place
  and activate its readers and other writer supernodes. Edge-driven calls reactivate
  their owner after execution. Their published results remain valid between calls.
- NBA visits deferred writer blocks in priority order. It checks each block's event
  gate and each writer's enable. Writers use operands published by Compute.
  Both an actual scalar change and an effective array write request another round.
- Output publishes final ports and evaluates deferred monitor and strobe arguments.

Compute bytes that contain gated or potentially interrupting work retain live
activity. Other bytes load and clear pending bits at entry. A same-round update
can activate an unvisited reader; state updates preserve the activity of readers
already visited for the next round.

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

The readable graph reports Compute ownership, event gates and ordered NBA blocks.
The manifest exposes `compute_functions`, operation membership and phase profiles.
Optional counters map executed operations to graph identities. The event model
writes `nba-stats.json` with in-place and deferred writer counts.

The options `inline-supernodes`, `branchless-publications`, `private-mux-regions`
and `compact-boundaries` default to `on`. In the playground Make workflows,
pass the corresponding names in `GRHSIM_CPP_DISABLE` to disable them.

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
