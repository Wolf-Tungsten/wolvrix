# GRHSIM operations in Wolvrix IR

The GRHSIM dialect shares Wolvrix IR's Design, Graph, Operation, Value,
LogicalType, use-def and JSON infrastructure with the GRH dialect.
`include/dialect/grhsim/ops.hpp` declares its operation kinds, and
`lib/dialect/grhsim/ops.cpp` registers their `OpDefination` contracts.

The [release pipeline](../grhsim.md) resolves cross-module references,
projects module logic to two states for reconstruction, flattens the
hierarchy and projects remaining Logic values to two states before
`grhsim-simplify-import`. This pass translates each event-driven GRH write
or call to the GRHSIM operation with the same name suffix and an explicit
`fire` operand. See the [import rules](../grhsim-rules/simplify-rules.md)
for the conversion of edge lists to pulses.

## Pure word operations

Each operation returns one two-state scalar logic value. Every operand is
also a two-state scalar. Widths count logical bits, including leading zeros.
The operations can be shared, cloned, folded and serialized before flattening.
The [reconstruction rules](../grhsim-rules/reconstruct-rules.md) bound pattern
matching to unsigned words of at most 64 bits.

| Kind | Ordered operands | Result | Example |
| --- | --- | --- | --- |
| `0x1000a grhsim.ctz` | unsigned word, empty result | zeros before the first one from the LSB, or operand 1 for zero | `ctz(6'b001100,7) = 2` |
| `0x1000b grhsim.clz` | unsigned word, empty result | zeros before the first one from the MSB, or operand 1 for zero | `clz(6'b000100,7) = 3` |
| `0x1000c grhsim.popcount` | unsigned word | number of set bits | `popcount(5'b10101) = 3` |
| `0x1000d grhsim.oneHotMux` | unsigned N-bit selector, then N data words in ascending bit order, N ≥ 2 | data word i for selector bit i, zero for no selection | `oneHotMux(3'b010,5,8,9) = 8` |
| `0x1000e grhsim.bitpack` | one or more fields, low field first | juxtaposed field bits, width equal to the sum of the field widths | `bitpack(2'b01,3'b110) = 5'b11001` |

Count results are unsigned and must represent every possible nonzero-input
count. For an N-bit operand the maximum is N for population count and N−1
for leading or trailing zeros. The empty result must match the result type,
so `ctz(4'b0000,3'b111)` returns 7. Packing preserves raw field bits.
Every selection data operand matches the result type. The producer must prove
mutual exclusion and set `atMostOneHot=true`. A missing or false assertion is
invalid. The OR of overlapping masks must retain its original semantics.

## Packed four-state operations

`0x1000f grhsim.packedLogic` is a pure operation with one result. Its
`packedOpcode` selects an operation from `grhsim_packed::Op`. A packed
N-bit value occupies a two-state scalar of width 2N, with 1 ≤ N ≤ 32.
The low half holds A and the high half holds A XOR B. For one bit the
codes for 0, 1, X and Z are 00, 11, 01 and 10 respectively.

* `Pack(A, B)` takes equal-width value and mask planes. For example,
  `Pack(2'b10, 2'b11)` yields `4'b0110`, representing `2'bxz`.
  `Value(p)` and `Mask(p)` recover the original planes.
* Unary operations take one packed word. Binary operations take the
  packed left and right operands in that order. Comparisons and
  reductions yield a packed one-bit result.
* `Select(condition, yes, no)` takes a packed one-bit condition followed
  by two packed data words of equal width. An unknown condition merges
  the branches bitwise, so `X ? 2'b01 : 2'b00` evaluates to `2'b0x`.

## Events and independent write ports

`grhsim.edgeDetect(event) -> fire` takes one scalar Logic bit and returns one
unsigned TwoState bit. Required attributes are `edge=posedge|negedge|both`,
`prevInit` (one-bit literal), `sampleScope` (normally `event-round`) and
`historyUpdate=unconditional`. History is sampled and updated once per event
round even if every writer is disabled. TwoState history cannot contain X/Z.
The emitter allocates its physical history; the operation itself defines
the semantics before Event partitions exist.

| Operation | Ordered operands | Result |
| --- | --- | --- |
| `grhsim.registerWritePort` | fire, enable, data | none |
| `grhsim.registerWriteMaskPort` | fire, enable, data, mask | none |
| `grhsim.registerWriteArrayPort` | fire, enable, index0 … indexK-1, data | none |
| `grhsim.registerWriteArrayMaskPort` | fire, enable, index0 … indexK-1, data, mask | none |
| `grhsim.registerFillPort` | fire, enable, data | none |
| `grhsim.latchWritePort` | enable, data, mask | none |

Clocked writes reference the original register through `regSymbol`; latch
writes use `latchSymbol`. Every writer has a unique nonnegative `writerOrder`
within its target state group. Writers apply in ascending numeric order and a
larger value wins overlapping bits; declaration/traversal order is not a tie-breaker.
Enable is one scalar Logic bit.
Fire is an edge-detect result, a legal OR/assign of such results, or a simplified
zero pulse; a raw clock or constant-one clocked write is invalid.

Data and mask keep the original state access width/domain rules. Indices address
the first K dimensions; data covers the remaining subarray. Mask is a bit mask
over that addressed width. Fill accepts the existing leaf-width broadcast or
full-width packed form. An equal-width `assign` expresses a shape view without
changing the state or source type. State reads and declarations remain GRH ops.

In an event-staged graph only, `grh.assign(x) {grhsim.zeroExtend=true}`
widens an unsigned two-state scalar to a strictly wider unsigned two-state
scalar. Operand 0 supplies the low bits of result 0 and the remaining bits are
zero. For example, `concat(3'b000, x:5)` becomes a marked assignment with an
8-bit result. Unmarked assignments still require equal widths.

```text
Before:
  grh.registerWritePort @q(enable, data, clk) {eventEdge=[posedge]}
After grh-to-grhsim, still without partitions:
  fire = grhsim.edgeDetect(clk) {
      edge=posedge, prevInit=1'h0,
      sampleScope=event-round, historyUpdate=unconditional
  }
  grhsim.registerWritePort @q(fire, enable, data) {writerOrder=0}
```

The base GRH write/call contracts keep their raw event operands.

## Tasks, functions and DPI

| Operation | Ordered operands/results | Required metadata |
| --- | --- | --- |
| `grhsim.systemTask` | fire, callCond, arguments; no result | name, procKind, hasTiming, eventDriven |
| `grhsim.systemFunction` | arguments; one original typed result | name, effect; sampleId/sampleScope for non-pure functions |
| `grhsim.dpicCall` | fire, callCond, input arguments, inout inputs; return, output arguments, inout outputs | targetImportSymbol, procKind, hasTiming, eventDriven |

Arguments/results within each DPI direction retain their import declaration
order. A return precedes output results. Counts, kind, scalar width and
signedness are checked against the original GRH `grh.dpicImport`. Calls without
events have constant-one fire and `eventDriven=false`; event-driven calls consume
pulses. Guarding and held results remain part of execution semantics.

`grhsim.systemTask` optionally carries the string attribute
`grhsim.literalFormat` for `name=write, firrtl.effectKind=printf` only. When
present, it supplies the logical first formatting argument; all operands after
`fire, callCond` are payload arguments. Attribute presence distinguishes an
empty format from a task with no formatting argument. The ordinary String
operand form remains valid, including dynamic and aliased formats.
GRHSIM sends both forms of FIRRTL `printf` to stderr without appending a
newline. A `write` without `firrtl.effectKind=printf` keeps its stdout destination.

`grh-to-grhsim` extracts only a direct scalar String `constant` in that first
argument position. Base GRH and SV emission retain the original representation:

```text
Before (base GRH):
  fmt = constant {constValue="value=%0d\\n"} : String
  systemTask(enable, fmt, value, clk) {
      name=write, firrtl.effectKind=printf, eventEdge=[posedge]
  }
After grh-to-grhsim:
  grhsim.systemTask(fire, enable, value) {
      name=write, firrtl.effectKind=printf,
      grhsim.literalFormat="value=%0d\\n", ...
  }
```

The task inherits the format operation/value semantic identities. A format
constant is removed only if extracting these edges leaves it unused and it is
neither a port nor a declaration/generate symbol anchor. This local cleanup
does not remove other dead computations. Monitor, strobe and terminal tasks
keep their original arguments.

Both `grhsim.systemTask` and `grhsim.systemFunction` optionally carry the
non-empty string attribute `hierScope`, recording the dot-separated relative
instance path preserved during hierarchy flattening or inlining for formatting
calls that may expand `%m`. When present, runtime `%m`/`%M` formatting appends
`"." + hierScope` to the model's runtime root scope (`RuntimeOptions.instancePath`
or the top module name), while shared format literals remain deduplicatable.

Known pure system functions can fold/CSE. Random functions have `effect=random`;
other non-pure functions have `effect=external`. Explicit `hasSideEffects=true`
prevents a normally pure function from being treated as pure. Non-pure functions
retain their sample identity and scope across partitioning.

## Deferred tasks and effect boundaries

`$monitor` and `$strobe` use `grhsim.systemTask`. An actual monitor call
registers the active monitor. Each strobe call enqueues a request for Output.
Compute publishes the displayed operands, and Output reads their final values
after convergence. The per-instance system state retains the active monitor,
any pending report, and the ordered strobe requests.

Compute retains external calls in execution order. Event and Output can read
previously published call results as held samples. The Compute producer owns
the actual call. Pure bitwise selection, prioritized selection and masked OR
use GRH bitwise operations, muxes and slices.

## Graph stages and validity

The release records `grhsim.simplify.imported=true` and
`grhsim.model="event-staged"` at import. Its [event schedule](../grhsim-rules/scheduling-model.md)
can be saved in a v2 partition checkpoint.

The following stages describe the [standalone transforms](../transform/grhsim-transforms.md)
used to analyze earlier graphs.

`grh-to-grhsim` records the selected `grhsim.logicDomain`. The converted graph
has explicit state types/InitSpec, no raw write/call ops, no hierarchy and
**no `grhsim.partition` attributes**. Optimizations preserve this.

Wolvrix IR discovers dialects from their registered op kinds. Its verifier
checks graph structure and each operation's local contract. The simulation
pipeline validates its phase boundaries and dependencies.

The split/partition passes assign string-vector `grhsim.partition` owner paths:

| Stage | Complete executable owner paths |
| --- | --- |
| `converted` | none |
| `event-output-split` | `[compute]`, `[event]`, `[output]` |
| `activity-partitioned` | Compute ops gain `[compute,supernodeKey,nodeKey]`. Writers with interleaved event gates move to `[nba]`. The graph records the ordered supernode DAG and its event gates. |
| `nba-partitioned` | Writers selected to break read/write cycles move to `[nba]` with their constant operands. `split-compute-nba` publishes the final Compute order and NBA blocks in the session. |

Event and Output each form a single owner. Design state declarations and DPI
imports remain shared. Every executable op belongs to one owner. Event provides
edge pulses, Compute provides ordinary values and held samples, and NBA
consumes operands published by Compute. Output executes delayed effects using the
final Compute values. Same-phase dependency graphs include effect-order arcs
and must be acyclic.

Store/load preserves string owner paths, types and graph attributes. The
resolved operation IDs in an NBA schedule belong to the current graph
instance and revision. Run `split-compute-nba` after loading a completed
checkpoint to get a schedule for that instance.
