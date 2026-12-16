# GRH-based GrhSIM transforms

These passes run through the ordinary PassManager on one flattened top Graph.
They use the [GrhSIM dialect](../grh/grhsim-dialect.md) on the same GRH design.
Conversion, unpartitioned optimization, all four split/partition passes and
the [C++ emitter](../emit/grhsim-cpu-st-cpp.md) form the production route.
The independent model, pass registry and CPU mapping have been removed.
See the [simulation workflow](../grhsim.md) for standard entries and evidence.

## Pipeline and options

Run the GRH frontend and ordinary GRH transforms first. The F22/F23 boundary is
explicit and stays before conversion:

```text
dead-code-elim (keep_declared_symbols=false)
  → expr-opt → used-bits → split-nodes
  → dead-code-elim (keep_declared_symbols=false)
  → constant-analysis
  → dead-code-elim (keep_declared_symbols=false)
  → alias-analysis → pattern-detect → common-expr
  → dead-code-elim (keep_declared_symbols=false)
  → grh-to-grhsim
  → split-event-output
  → activity-partition
  → split-compute-nba
  → emit/grhsim/cpu-st-cpp.cpp
```

| Pass | Options | Defaults |
| --- | --- | --- |
| `grh-to-grhsim` | `-top`, `-logic-domain=2state|4state` | the unique top, 2state |
| `expr-opt` | `-top`, `-semantics=2state|4state` | the unique top; 4state; declaration anchors off |
| `used-bits` | `-top`, `-semantics=2state|4state` | the unique top; 4state; declaration anchors off |
| `split-nodes` | `-top`, `-semantics=2state|4state` | the unique top; 4state; declaration anchors off |
| `constant-analysis` | `-top`, `-semantics=2state|4state` | the unique top; 4state; declaration anchors off |
| `alias-analysis` | `-top` | the unique top; declaration anchors off |
| `pattern-detect` | `-top`, `-semantics=2state|4state` | the unique top, 4state, declaration anchors off |
| `common-expr` | `-top` | the unique top; declaration anchors off |
| `split-event-output` | `-top` | the unique top |
| `activity-partition` | `-top`, `-max-supernode-nodes`, `-merge-when-size`, `-merge-trace`, `-absorb-state-reads` | the unique top, 35, 5, no trace, 1 |
| `split-compute-nba` | `-top` | the unique top |

Factory arguments use `-key=value`, as with other ordinary passes. An explicitly selected top must
exist; without `-top` there must be exactly one top. Reports are diagnostics,
not executable plans.

## grh-to-grhsim

Conversion replaces the six writers and task/function/DPI calls in place,
preserving result identities, declarations, common computation and arrays.
It creates detectors for raw events and joins multiple pulses with one-bit OR.
The original operations retain their SemanticTree membership. Explicit event
boundaries follow their raw values to the detectors, and data boundaries follow
the writer operand slots. An extracted literal format keeps its named source
boundary without an operand slot.
Writer priority, process/timing data, call effects and sample identities become
explicit. Logic-domain selection updates real types/constants/InitSpec rather
than leaving a hidden emitter projection.

The result records `grhsim.logicDomain` and has no virtual ownership or session
artifact. Event/Output extraction keeps system calls in Compute. Repeating conversion on a valid
converted graph with the same domain is a no-op. Unsupported source contracts
are checked before mutation. An unexpected failure after mutation records a
workflow failure, which prevents resumption into optimization or emission.

## expr-opt

This standalone pass is the GRH counterpart of GSIM's first `ExprOpt`. It
operates on an unpartitioned ordinary GRH graph before `grh-to-grhsim` and
performs the same-arm MUX expression rewrite. The caller runs
`dead-code-elim` before this pass, matching GSIM's explicit
`RemoveDeadNodes → ExprOpt` boundary. ExprOpt itself does not run DCE or
semantic-tree pruning. It uses an empty declaration anchor set by default and
leaves any newly dead alias rows for the caller's next explicit DCE.

F32 preserves the mux result's original Node and each arm's independent Node;
it does not union their identities to implement an expression rewrite. Removing
the discarded arm and condition transports the surviving source boundary to the
assignment operand slot. Structural equality checks ordered operands, complete
types and functional attributes (including `grh.combArrayUpdate` update groups).
Different inputs, state samples and external calls are not equal merely because
they have identical types or no local definition. An explicit work stack handles
deep shared expression DAGs without recursive expansion.

`-semantics=2state` compares constant payloads after X/Z-to-zero interpretation.
The default `4state` mode compares the retained four-state payloads; true
TwoState values already have that type's two-state interpretation. F32 capture,
`grhsim_flow.py` and the FIRRTL canonical pipeline explicitly select `2state`
for ExprOpt, UsedBits and SplitNodes without changing frontend type labels or
source provenance. Current F32 behavior acceptance uses that binary mode;
historical four-state evidence retains its original scope. F32 closed on
2026-11-18 with preliminary user acceptance of the current result and performance.
The retained package-v31 passed the combined 20-test regression. Full five-boundary
inventory evidence is from package-v25; package-v31 has a completed native timing
diagnostic. Strict full-design semantic proof and the original formal performance
gate remain unmet; this acceptance does not broaden the supported pass window.

## used-bits

This standalone pass is the GRH counterpart of GSIM's `UsedBits`. It runs
backward demand analysis and state/value prefix narrowing on the whole
ordinary GRH graph before conversion; DCE remains the caller's explicit pass. Declared symbols and
generate-group members are ignored as liveness roots by default; ports,
state/effect roots, and externally used values remain observable. SemanticTree
IDs are preserved on surviving operations and values; the pass does not prune
the semantic tree.

Indexed state reads demand every bit of each index operand, independently of
the bits demanded from the selected row. Arithmetic prefix narrowing for
`add`, `sub` and `mul` requires TwoState operands and results, or explicit
`-semantics=2state` on `used-bits` and `split-nodes`. This option selects the
simulation X/Z-to-zero interpretation without relabeling original FIRRTL types
or source provenance. The default (`-semantics=4state`) preserves unknown high
input bits, which can make even the low arithmetic result bits unknown.
F32 capture explicitly selects `2state` and records `window_semantics`;
historical captures without that field retain their original interpretation.

F32 propagates sparse array regions through array construction, static/dynamic
selection and `grh.combArrayUpdate`. Ordered updates are analyzed backwards: only a
known, enabled, in-range write removes prior-value demand. Constant controls and
indices use the selected mode, including X/Z-to-zero interpretation in `2state`;
unresolved controls and dynamic indices preserve all potentially selected
dependencies. Array shape is
retained; unobserved scalar payload bits may be zero padded when a fixed-width
array operand still requires its original type. Dynamic read expansion is bounded
at 256 selectable blocks; larger cases conservatively retain the source array.
That bound is an optimization limitation, not an additional semantic capability.

Narrowed exact endpoints retain original `sourceWidth/sourceSigned` and update
`sourceBitOffset/sourceBitWidth`. Ambiguous multi-cell source projections remain
at their original width rather than inventing an endpoint geometry. Unknown
constant and initializer payloads use binary literals to preserve individual X/Z
bits in `4state` when the result is not a complete hexadecimal digit. Explicit
`2state` flattens those payloads before projecting or narrowing them.

Changing an array leaf stride materializes at most 65,536 cells per value.
Larger values retain their full leaf demand before propagation, including the
widths of reads that would otherwise require reconstructing that array. This is
a per-value expansion budget, not a bound on total graph growth. Equal-width
views keep the packed bitmap without per-cell slices. If a view changes cell
boundaries (for example `[2]` with 8-bit leaves to `[4]` with 4-bit leaves),
reconstruction restores the original input layout before projecting the new
leaves; the two narrowed layouts cannot be connected by a type-only view.

## split-nodes

`split-nodes` is the first F23 ordinary-GRH structural pass. It consumes the
static slice demand exposed by `used-bits` and projects unsigned scalar
expressions (`assign`, bitwise operations, `not`, `mux`, `concat`, slices,
arithmetic, shifts, replication and constants) at the demanded ranges. The resulting narrow producers are
rewired into the existing slice users. Unsigned scalar pure expressions are
eligible. F32 adds static projections of `grh.combArrayUpdate`, including dynamic
update controls/indices through exact equality and mux selection under the
selected interpretation.
Unsigned scalar register families with constant initialization can be split with
corresponding current/next members, initialization, writers and events.
Next-expression cut points propagate
through assignments, muxes, bitwise operations, static slices and concatenations,
including dependent register families. TwoState add/sub/mul, and operations
selected with `-semantics=2state`, may use the required low prefix. Default
FourState arithmetic computes at the original width before selecting bits.
Signed expressions and unsupported state/array forms remain outside this
subset. Scalar cuts use GSIM's static reference and producer components: a cut
must have enough component boundaries to cover crossing ranges plus the
width-dependent penalty (0/2/4/8/16 for intervals of at least 128/64/32/16/fewer
bits since the last cut). These are static expression counts, not runtime
frequencies. Whole-value users contribute crossing cost and are reconstructed
with concatenation when a split is accepted. Incompatible mux/bitwise component
partitions remain one computation; non-materializable state families expose no
virtual child boundaries.

The pass never performs liveness deletion or calls `dead-code-elim`. The old
wide producer remains in the graph so the caller can inspect the transformation;
the explicit `dead-code-elim` immediately after this pass is responsible for
reclaiming it when it has no remaining users.

Actual Node replacements retire their parent during splitting, allocate fresh
child identities and preserve original names by reserving them against collisions.
Native bit-slice lineage and exact source bit/array projections describe each
replacement. Whole observable outputs are reconstructed from the required slices;
unobserved gaps need no member. Independent static snapshots export this geometry
without enabling an evolution trace. A Node that merely becomes unused remains
in the inventory until explicit DCE; physical dead rows do not create extra Nodes.
Source edges follow the original target and operand slot, including pure forwarding
and shared physical values with distinct source identities. Each logical owner of
a shared anchor has its own cut plan and retirement decision. A concatenation
child that forwards a named one-bit operand keeps an explicit assignment so
`alias-analysis` can retire the child name and preserve the operand's identity.
An unrelated ambiguous source slot does not block another owner's exact references.
Unresolved slots retain their original candidates. Anonymous helpers do not become separate
logical split candidates. Reconstruction operations belong to their actual
consumers and stop at existing child source boundaries. Multi-event writer
bindings retain each clock/reset value and its actual new writer slot.

Focused source attribution borrows the smaller live boundary-row index for the
source value or consumer Node. It filters the full value identity, target and
actual user/operand slot, including wildcard rows, before applying the existing
single-owner fallback. Within each consumer's read-only analysis, a use-list
closure identifies subtrees that can contain the focused source. Other subtrees
contribute their width without repeating their component inference; this applies
only when collecting one source's direct references. The closure follows value
boundaries, including unowned helper results. No boundary vectors or inference
results are retained across graph mutations. The pass summary records
`focused-boundary-visits`, `direct-component-visits` and
`focused-dependency-visits` so scaling regressions can bound work without timing
tests.

Producer components are memoized within an unchanged analysis epoch. Each entry
keeps the complete value identity, expansion state and a conservative interval
of singleton Node owners that can change its boundary interpretation. Reuse is
allowed only outside that interval. Cyclic inference publishes no memo entries;
expression rewrites and state-cut changes clear the memo, and design revision
changes invalidate it before reuse. An external producer whose expanded result
is unconditionally SPACE returns its whole Source boundary directly. Forced
roots and register-read partitions retain their normal inference.

## constant-analysis

`constant-analysis` is the standalone ordinary-GRH pass after the second
explicit DCE. It supports the current SemanticTree/SemanticNode and
`grh.combArrayUpdate` contracts.

The pass walks the acyclic graph in producer order and evaluates pure logic
expressions whose operands are already represented by constants. Supported
arithmetic, comparisons, logic, mux, concatenation, replication and slice
operations are rewritten in place as `grh.constant` while
retaining the result identity and source metadata. Division and modulo by a
proven-zero divisor are left unchanged so the existing runtime contract is
preserved. Pure system functions supported by the shared evaluator (such as
`clog2`) are folded; sampled or effectful system functions stay opaque.

`-semantics=2state` interprets each X/Z literal bit as zero before the relevant
evaluation step, while retaining the original value type and source identity.
The default `4state` path retains conservative unknown-bit behavior. The Python
API accepts `top=...` and `semantics='2state'|'4state'`; unknown named options
still fail. Muxes with equal-width constant arms and identical bit patterns
fold even when the selector is dynamic. Binary identities simplify
`x | 0`, `x & all_ones`, and the unsigned one-bit `mux(c, 1, 0)` to
assigns when the operand and result types match exactly. These rewrites keep
the live operand's source slot. Other local facts include and-zero/or-ones,
binary multiply-zero, and proven unsigned comparisons.

Array analysis preserves shape and ordered last-writer priority. It can prove
whole arrays or individual static/suffix regions, and invalidates regions that
may be changed by unresolved enable/index inputs. For example,
`r = update(base, enable=1, index=1, data=7; enable=1, index=1, data=9)` proves
`r[1] == 9`; other elements still depend on `base`. Constant rewriting retains
the same result op/value identity and the exact remaining Node owners/source
bindings. It does not copy operand owners onto the output merely because they
share a constant value. A binary unsigned dynamic index with a bound supplied
by its width can also fold a uniform lookup. For `grh.sliceArray(table, index)`,
a 4-bit `index` selects only the first 16 entries of `table`; if all reachable
entries are 1, the result is 1.

State and FIRRTL memory-tagged storage use an initialized invariant: the
initial value must be proved and every possible writer must preserve it,
including enables, holds, ordered masks, addresses, events and reset behavior.
For a cell initialized to zero, a conditional zero write preserves the
invariant even before the first edge; a conditional write of seven does not.
A reset returning a changing register to its initial value also does not
prove that register constant. Read-enable/latency pipeline state and sampled
effects retain their normal behavior.

Two-state analysis retains each bit that agrees with its initialized value
on all possible writes. For example, a three-bit field initialized to `000`
and only written with `100` keeps constant low bits `00`. A static read of
those bits folds while the high bit remains stateful. Every writer is checked
separately; guaranteed cross-writer overwrites are not inferred. Random/readmem initialization,
uncovered rows, unresolved external calls and raw non-lowered memory ops are
not folded by this proof. GSIM's same-write-payload constantMemory heuristic
does not supply the missing initialization proof and is recorded as a policy
difference rather than adopted as an oracle.

Producer order uses a Kahn traversal with a dense pending-input counter per
operation. It counts each operand use whose value has a producer, then
decrements once per matching result-user entry. Repeated inputs and multiple
results from one producer retain their full use multiplicity. The ready queue
also stores the final order, so the traversal visits each operation and edge
once without rescanning a high-fanin consumer's complete operand list.

The pass does not remove dead operations, run `simplify`, or reclaim
SemanticTree rows. A following explicit `dead-code-elim` owns that liveness
boundary; this keeps constant propagation independently measurable and lets
callers choose declaration retention explicitly. It requires an unpartitioned
ordinary GRH graph; use `-top=<graph>` when a design has more than one top
graph and choose the explicit semantics option above. Declarations, writers
and effects remain present after constant propagation; the explicit DCE owns
their liveness boundary.

F33 validation includes independent integer/array/event oracles, multiple
owners/results, overlapping/disjoint two-port masks and reset-priority
negatives. A real FIRRTL fixture exercises the accepted prefix and a ten-step
state/memory trace with Node annotations both enabled and disabled. The local
native suites and two paired batch16 fixtures pass; this is bounded behavior
evidence, not a full-chip conclusion. The full plan and current limits are in
[the F33 implementation record](../../../pdocs/firrtl-ingest/F33-constant-analysis-dce-alignment-plan.md).

Functional paired captures use an external supervisor with a locked budget of
twice each matched three-sample GSIM median. Independent fresh graphs are
constructed through Q0 before calibration timing. The private Python
`_run_pass_batch` entry compiles options and prepares normal native managers
before the native start event, runs each independent graph once, then emits
end before timing/diagnostic serialization. It preserves normal verification,
retention and Node maintenance. Timeouts remain failed evidence and trigger
optimization; they are not retried unchanged with a larger budget. Formal
performance acceptance remains a later, separate stage.

## alias-analysis

For a graph with a SemanticTree, `alias-analysis` reads the right-hand-side
root of each ordinary Node with a single assignment and one named predecessor.
The root must be a named reference, optionally with constant array indices.
An array destination requires a whole-value assignment and an ordinary source
Node. Port, state, memory and external effect Nodes keep their identities.

The pass resolves chains on the input graph, then substitutes the source
expression at each consumer and retires the forwarding Nodes. For example,
`row = bank[1]; item = row[2]` can forward `bank[1][2]`. Array selections and
type views preserve the ordered indices and the original GRH consumer type.
Boundary records follow the surviving named source and the exact consumer
operand. The fourth DCE reclaims unused operations and values.

For legacy graphs without a SemanticTree, the pass forwards same-type scalar
assignments and full-width scalar slices.

## pattern-detect

`pattern-detect` recognizes the ordinary-GRH pattern
`(concat(high, low) == constant)` and rewrites it to two narrower equality
tests joined by `and`. Each generated comparison carries the source slot for
its corresponding concat field. In the two-state FIRRTL pipeline the pass
also rewrites a single-bit selection of a shifted one to a comparison against
the shift amount, with bounds checks for the selection and any low truncation.

## common-expr

`common-expr` shares structurally identical pure scalar expression trees. It
uses the GSIM thresholds (at least five copies, a width above 256 bits, or a
duplicate with multiple distinct consumer operations), rewires duplicate users to one representative,
and leaves duplicate rows for the final explicit DCE. Effectful, port-bound,
aggregate and constant producers are excluded from this pass. Declared symbols
do not become liveness roots; they can still participate in a proven pure
expression share.

Expression signatures contain only the local operation kind, full result type,
exact non-provenance attributes and ordered canonical IDs of the operands.
Interning compares the complete signature after hashing; a hash collision cannot
establish expression equality. An explicit postorder stack computes these IDs,
so shared DAGs do not expand into repeated expression strings and deep chains do
not consume the C++ call stack. Floating attribute payloads retain their exact
bits. Sharing unions operation/value SemanticIds and origin/node metadata before
redirecting users; provenance remains outside the functional signature.
Consumer fanout is captured before any replacements; repeated operand uses by
one operation count as one consumer, matching GSIM's distinct downstream nodes.
Array updates act as value-identity leaves in expression keys. Sharing requires
a common execution owner and retains the first eligible representative.

These three passes accept unpartitioned SemanticTree and `grh.combArrayUpdate`
graphs through the fourth explicit DCE. Conversion preserves the SemanticTree. The F34 Make entry points cover native
regressions, GSIM stops, reference collection, and R0–R4 capture.
[F34 plan and results](../../../pdocs/firrtl-ingest/F34-post-third-dce-alignment-plan.md)

Bit-level narrowing and structural splitting are performed by the ordinary-GRH
`used-bits` and `split-nodes` passes before conversion. No converted-graph
bit-register packing pass is part of this pipeline.

## Phase extraction and partitioning

`split-event-output` follows use-def dependencies from the Event and Output
roots. It moves exclusive computations and makes copies for shared pure/read
dependencies. State declarations and external call identities remain shared.
Compute owns system calls, including the scheduling of deferred output.
`activity-partition` uses SemanticTree membership and anchors to build the Node
graph. Writers to one state with an equivalent normalized event gate belong to
one write node. A gate is either unconditional or the disjunction of a sorted,
deduplicated list of edge detector pulses. Distinct gates within one state
follow `writerOrder`. If a gate recurs in nonadjacent writer groups, all
writers to the state move to NBA.

Compute supernodes use one gate each. A write or void call supernode exposes no
results. A result call supernode may expose the held DPI results. Shared
computations stay in combination supernodes. A private predecessor can join
the event supernode that consumes it. The optional `-merge-trace` TSV records
semantic members, dependency edges, contractions, and order.

`split-compute-nba` adds ordering constraints from each Compute state read to
every in-place write to that state in a different supernode. It uses strongly
connected components to identify conflicting states and moves their writers
to NBA. NBA consumes published Compute operands and local constants. Writers
to overlapping parts of the same state follow `writerOrder`. The final Compute
order schedules each ready write supernode as soon as its dependencies permit.

## Checkpoints and validation

Wolvrix IR JSON preserves phase owners, event gate membership, and the Activity
graph. Compute paths have the form `[compute, supernode, node]`. Event, Output,
and NBA each use a single-component path. After loading an `nba-partitioned`
checkpoint, run `split-compute-nba` to rebuild the current session's
`NbaSchedule`. A changed graph revision invalidates the resolved schedule.
Validation checks operation ownership, published values, event gates, writer
order and acyclic execution dependencies.
