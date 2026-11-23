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
  → alias-analysis → pattern-detect → comm-expr
  → dead-code-elim (keep_declared_symbols=false)
  → grhsim-dialect-translate
  → split-event-and-output        (first virtual partitions)
  → split-nonsink-and-sink
  → partition-nonsink
  → partition-sink                (first SinkSchedule artifact)
  → emit/grhsim/cpu-st-cpp.cpp
```

| Pass | Options | Defaults |
| --- | --- | --- |
| `grhsim-dialect-translate` | `-top`, `-logic-domain=2state|4state` | the unique top, 2state |
| `expr-opt` | `-top`, `-semantics=2state|4state` | the unique top; 4state; declaration anchors off |
| `used-bits` | `-top`, `-semantics=2state|4state` | the unique top; 4state; declaration anchors off |
| `split-nodes` | `-top`, `-semantics=2state|4state` | the unique top; 4state; declaration anchors off |
| `constant-analysis` | `-top`, `-semantics=2state|4state` | the unique top; 4state; declaration anchors off |
| `alias-analysis` | `-top` | the unique top; declaration anchors off |
| `pattern-detect` | `-top`, `-semantics=2state|4state` | the unique top, 4state, declaration anchors off |
| `comm-expr` | `-top` | the unique top; declaration anchors off |
| `split-event-and-output` | `-top` | the unique top |
| `split-nonsink-and-sink` | `-top`, `-mem-min-bytes` | the unique top, 64 |
| `partition-nonsink` | `-top`, `-max-supernode-nodes`, `-segment-penalty`, `-semantic-nodes` | the unique top, 128, 1, 0 |
| `partition-nonsink` clone options | `-clone-shared`, `-clone-max-fanout`, `-max-clones`, `-clone-lossy-compare` | 1, 8, 250000, 1 |
| `partition-nonsink` hint/cost options | `-firrtl-nodes=off|prefer|auto`, `-cost-model=legacy|bytes`, `-report` | auto, legacy, no report |
| `partition-sink` | `-top`, `-enable-guard-min-size` | the unique top, 8 (0 disables hoisting) |

Factory arguments use `-key=value`, as with other ordinary passes. An explicitly selected top must
exist; without `-top` there must be exactly one top. Reports are diagnostics,
not executable plans.

## grh-to-grhsim

Conversion replaces the six writers and task/function/DPI calls in place,
preserving result identities, declarations, common computation and arrays.
It creates detectors for raw events and joins multiple pulses with one-bit OR.
Writer priority, process/timing data, call effects and sample identities become
explicit. Logic-domain selection updates real types/constants/InitSpec rather
than leaving a hidden emitter projection.

The result is `grhsim.stage=converted`, with no virtual ownership or session
artifact. Event/Output extraction, monitor history and small/large selection
do not happen here. Repeating conversion on a valid converted graph with the
same domain is a no-op. Unsupported source contracts are checked before
mutation. An unexpected failure after mutation marks `conversion-failed`,
which is not a valid checkpoint and must not continue into optimization/emit.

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
types and functional attributes (including `kCombArrayUpdate` update groups).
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
selection and `kCombArrayUpdate`. Ordered updates are analyzed backwards: only a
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
eligible. F32 adds static projections of `kCombArrayUpdate`, including dynamic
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
`kCombArrayUpdate` contracts.

The pass walks the acyclic graph in producer order and evaluates pure logic
expressions whose operands are already represented by constants. Supported
arithmetic, comparisons, logic, mux, concatenation, replication and slice
operations are rewritten in place as `kConstant` while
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
by its width can also fold a uniform lookup. For `kSliceArray(table, index)`,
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

These three passes accept unpartitioned SemanticTree and `kCombArrayUpdate`
graphs through the fourth explicit DCE. The support gate rejects annotated
graphs at dialect translation. The F34 Make entry points cover native
regressions, GSIM stops, reference collection, and R0–R4 capture.
[F34 plan and results](../../../pdocs/firrtl-ingest/F34-post-third-dce-alignment-plan.md)

Bit-level narrowing and structural splitting are performed by the ordinary-GRH
`used-bits` and `split-nodes` passes before conversion. No converted-graph
bit-register packing pass is part of this pipeline.

## Region extraction and state sinks

`grhsim-split-event-and-output` requires `converted`. It computes backward
demands from detectors, output/inout bindings, monitor/strobe and ordinary
effects. Exclusive pure computations/reads move; computations needed by more
than one region get one copy per destination. State declarations remain shared,
including dynamic-address array reads that still refer to their original state.
The result is `event-output-split`, with owners `[general]`, `[event]`, `[output]`.

Detectors and histories are not cloned. General effects have explicit causal
`grhsim.effectOrder`; pure producers appended by rewrites cannot reorder
independent calls. Cross-region call/random results use a held
`grhsim.sampleBoundary`, retaining the original effect/sample identity. Graph
metadata `grhsim.effectPolicy=single-original-call` records this choice. This
explicitly differs from the frozen legacy DPI fixture that invokes the same
call again in Output; it is not evidence of legacy C++ call-count equivalence.

Event monitor/strobe tasks receive `grhsim.timeslot=event`, requiring sticky
trigger accumulation throughout an eval. Free tasks receive `timeslot=change`:
typed zero-initialized history registers, comparisons over callCond/arguments,
and `grhsim.history-write` operations in Output. All history writes commit
together after Output and outside the General convergence loop.

`grhsim-split-nonsink-and-sink` requires `event-output-split`. Logic states with
`ceil(totalWidth/8) >= mem-min-bytes` use large storage; remaining states and
Output histories use small storage. Shape does not decide the policy. General
writers acquire `[general,small-sink]` or `[general,large-sink]`. A pure parameter
cone moves with a writer only when every use belongs to that one writer;
cross-writer computations and effects stay `[general,nonsink]`. Large writer
parameters are sampled in General, then committed later. No schedule, physical
layout or persistent membership tree is published by either split.

## Activity partitioning

`grhsim-partition-nonsink` requires `nonsink-sink-split`. It first builds
execution nodes, then partitions their Node DAG into supernodes. Each nonempty
node contributes exactly one to `max-supernode-nodes`, regardless of its op
count, result width or diagnostic work. Node identities survive supernode
merging. No op/work capacity splits a node.

### Execution node construction

With `firrtl-nodes=prefer|auto`, SemanticTree associations determine hinted
regions. Field and Element IDs normalize to their nearest Declaration or
Expression ancestor; independent flattened instances retain different IDs.
An operation's direct associations take precedence, with result associations
as a fallback. The complete source expression forms one node, rather than one
node per primitive operation. Legacy schema-v2 member associations remain a
fallback for checkpoints without SemanticTree coverage. Their identity includes
source unit, circuit, module, instance path and node name. Bundle field paths
normalize to their source family; arrays
retain shape. Roots are not required and origins never manufacture members.
Identical membership sets within one clock-dependency class form one execution
node. A shared CSE operation with
multiple families receives one shared owner, distinct from the private
regions of those families. Overlapping sets do not authorize transitive union
or reconstruction by cloning.

The provisional quotient includes actual data and ordered-effect arcs. Cyclic
components identify conflicting/nonconvex groups; only nonsingleton groups in
those components lose grouping and fall back to MFFC. Unaffected hints remain
usable. State reads and effectful operations stay explicit boundary nodes.

Remaining operations form maximal fanout-free cones, traversing reverse
operation topology. An upstream pure operation joins a cone only when all
its real consumers are already in that same unhinted cone. Fanout that
reconverges within one cone is allowed; consumers outside it, graph outputs,
hinted nodes and state/effect boundaries prevent absorption. There is no
op-count or work cutoff. `semantic-nodes=1` additionally retains declaration
result anchors as MFFC boundaries, including declarations represented only by
SemanticIds. Internal operation provenance alone is not a declaration-result
anchor. `firrtl-nodes=off` uses MFFC for all ordinary
logic while preserving source attrs.

Simplify/CSE before partitioning remain annotation-transparent. No source
root is kept alive or recreated. Owners become
`[general,nonsink,sn_<key>,node_<key>]`; keys retain literal attribute text
across rename/reindexing. Actual node and supernode quotients must be acyclic.
Subsequent simplify operates within these actual execution owners.

### Clock-dependent computation

Before building nodes, the partitioner records every EventEdge input clock
value and output pulse as a root. In nonsink topological order, an operation
is clock-dependent when a result is a root, an operand is a root, or an operand
comes from a clock-dependent nonsink producer. This follows real dataflow only:
neither an ordered-effect arc nor the fact that a register has a clocked writer
marks an otherwise independent state read. Dynamic read indices still carry
their ordinary operand dependencies.

The resulting boolean class is a hard boundary in source-family grouping,
MFFC absorption, all greedy contractions and interval packing. For example,
`not(input_clock)` and an independent `read(q) + data` cannot share a nonsink
execution owner even if they have the same SemanticTree family. Similarly,
an Event pulse OR and unrelated delayed register reads remain separate.
State subscriptions, ordered-effect arcs and result publication fanout remain
unchanged; only their destination owner keys change. A data publication still
activates its real consumers, including a clock-dependent effect when needed;
it does not activate an unrelated producer in the reverse direction.

This class separates clock-dependent work from independent data. It does not
separate individual clocks, raw clock levels from pulses, or effects from their
necessary fire/enable checks. Event-driven DPI/task effects must still run at
each fresh edge. Shared Or/Assign fire controls require the emitter's direct
Event-leaf subscriptions so that a held true join does not hide a later edge.
The partitioner stores its class in local byte vectors and an execution-owner
lookup; it adds no operation attributes or runtime bitmap.

### Supernode construction

The upper partitioner receives only Node DAG edges and whole-node capacities.
Legacy mode coarsens chains/inputs/siblings with an acyclic quotient, then
uses dynamic programming over topological intervals. Both steps refuse a
merge across clock-dependency classes. Bytes mode skips greedy
coarsening. Both minimize distinct incoming boundary values plus a per-group
penalty: `sum(rate * payload) + segment-penalty`. Payload is 1 in legacy
mode, or actual boundary bytes in bytes mode. A producer's nonnegative integer
`grhsim.activity` supplies its rate; absent/zero uses 1. Raw inputs and Event
pulses participate. Cost overflow is diagnosed before mutation. Op work is
never read by the upper partitioner and firing-times-work is not part of its
objective. Neither heuristic promises a globally optimal partition.

Greedy ties use descending link weight, then ascending source/target pair.
Equal predecessor lists merge in node order, advancing the anchor when a
merge exceeds capacity; member order and topological ready-queue order stay
deterministic. Sorted quotient edges supply link counts directly, while
content hashes only look up predecessor groups and never choose merge order.
`WOLVRIX_SIMPLIFY_PHASE_TIMING` reports quotient, candidate, merge and reorder
time for each coarsening attempt.

A 180-op FIRRTL node, a 180-op MFFC node and a one-op pure node each cost one
unit of capacity. A node containing `grhsim.system-task` instead costs
`max(1, ceil(totalTaskArgs / 16))`, capped at `max-supernode-nodes` so an
indivisible large node can occupy a group by itself. `totalTaskArgs` sums each
task's operand count minus two: operand 0 is the normalized fire, operand 1 is
the user enable, and operands 2 onward each emit one C++ `TaskArg`. For example,
`system-task(fire, enable, a)` costs 1, a task with 16 payload operands costs 1,
and a task with 17 costs 2. Ordinary nodes retain capacity 1. Both greedy
coarsening (all three modes) and interval segmentation sum these capacities;
they never split a node, change its operands or reorder its effects.

This bound addresses the measured v5 compile timeout. Clock/data isolation
placed 128 existing log tasks, with 68,841 expanded `TaskArg` elements, into
one 13,760,268-byte/400-line function. The same tasks previously occupied 39
owners, the largest 642,716 bytes. Its TU was the sole unfinished object at
the 330-second deadline; all other 406 objects completed by 143 seconds.
At capacity 128 the new budget normally allows about 2,048 payload arguments
per group; a single task larger than that remains legal and indivisible.
The source grouping is the strongest explanation for the long tail; no LLVM
pass timing was measured. Existing emitter line/file limits remain separate.

`nodes`, `supernode-nodes` and `supernode-max-nodes` retain actual node counts.
`task-args`, `task-nodes`, `task-weighted-nodes`, `task-clamped-nodes` and
`node-max-task-args` describe the task expansion. `node-capacity-units`,
`supernode-capacity` and `supernode-max-capacity` report the separate capacity
budget. `coarsen-mode0-accepted` through `coarsen-mode2-accepted` count accepted
coarsening attempts, not nodes or merges. The analysis stores one local
`uint32_t` capacity per node and adds no per-operation attributes.

### Optional cloning and configuration

One bounded optional clone round considers cheap scalar TwoState transforms
whose varying input already reaches the destination execution group. Eligible
not/assign and constant xor/add/sub operations, and optionally eq/ne, copy into
an existing destination node in the same clock-dependency class. In particular,
a data-only transform is not copied into a clock-dependent owner merely because
its input is already available there. Supporting constants remain neutral and
follow an accepted clone. Cloning adds ops,
not node count; it neither reconstructs FIRRTL expressions nor exceeds the
separate clone-count/fanout limits. Actual dependency/schedule verification
still applies. Cross-owner simplify cannot undo execution ownership.

`grhsim.nonsinkConfig` is
`v6/maxSupernodeNodes/segmentPenalty/semanticNodes/cloneShared/cloneMaxFanout/maxClones/cloneLossyCompare/firrtlNodes/costModel/semantic-tree-mffc-clock-task-v1`.
Old work limits, leaf fusion and completed checkpoints without clock separation or the task budget require
an explicit restart at nonsink-sink-split. Thresholds are never converted from
op/work units to node counts. Schema 1 source checkpoints require re-ingest.
Python uses `max_supernode_nodes`; Make exposes
`XS_GRHSIM_MAX_SUPERNODE_NODES` and
`GRHSIM_REEMIT_MAX_SUPERNODE_NODES`. Defaults are auto/legacy/128 nodes: use
available hints, otherwise MFFC. Explicit off remains an ablation option.

`grhsim.nonsinkHintStats` and the optional text report are a snapshot after
partition/clone and before later simplify. They separately report source
coverage, FIRRTL/shared/MFFC/boundary node counts, cyclic conflict fallback,
node counts per supernode, actual boundary/consumer bytes and optional clone
counts. Work totals/maxima are diagnostic only. Boundary census includes
sink/event/output users. Replay can re-emit the same snapshot; it never
reinterprets it as the later physical layout. `hint-analysis-us` covers node
analysis, partitioning and reporting, rather than an isolated indexing timer.

The post-clone report also records `node-data-edges` and
`supernode-data-edges`: distinct directed producer/consumer pairs within the
nonsink DAG. Repeated operands and multiple values between the same pair count
once. `*-dependency-edges` additionally include ordered-effect arcs.
`nonsink-internal-boundary-value-targets` counts distinct `(value, target
supernode)` pairs crossing nonsink supernodes; the external counterpart counts
inputs and values produced outside nonsink. Their sum is
`nonsink-boundary-value-targets`. These are structural partition snapshots,
including constant boundaries, before emitter elisions and activation policy.
They must not be substituted for final runtime change-detection edge counts.

## Sink groups and SinkSchedule

`grhsim-partition-sink` requires `nonsink-partitioned`. It refines small/large
sinks by canonical clock/fire signature, per-state priority rank and eligible
shared enables. Private parameter cones follow their writer. Owners become
`[general,small-sink,group_<key>]` or the large-sink equivalent.

The pass publishes the first cross-pass artifact in the existing SessionStore:
`transform/grhsim/sink-schedule.hpp`. `SinkSchedule` has a DesignStamp, sink
configuration hash, completeness flag, `sinkGroups`, `generalRuns` and
`largeCommitRuns`. Groups contain their PartitionKey, fire (empty for latch)
and hoisted guards. Each run contains its PartitionKey, ordered original writer
IDs and `directNonsinkRoots`. General prerequisites include transitive data and
effect-order dependencies; large commit runs consume the snapshots already
sampled in General and have no prerequisite roots.

The schedule stores the prerequisite graph once, rather than copying a full
ancestor closure into every interleaved writer run:

- `nonsinkKeys[i]` is the unique logical leaf PartitionKey at topological ordinal
  `i`. It retains all four owner components, including the enclosing supernode
  and leaf; it is not a GRH OperationId or an emitter execution index.
- `nonsinkPrerequisiteOffsets` has `nonsinkKeys.size() + 1` entries, starts at zero
  and ends at `nonsinkPrerequisites.size()`. Its half-open range `[offsets[i],
  offsets[i+1])` selects leaf `i`'s immediate prerequisites in the CSR edge array.
- Each `nonsinkPrerequisites[e]` is a leaf ordinal strictly smaller than its
  target row `i`. Data dependencies and explicit effect-order dependencies both
  contribute edges.
- Each run's `directNonsinkRoots` is a sorted unique list of the first nonsink
  leaves reached from that run's writers through their sink-local parameter
  cones. It is the input to closure expansion, not a list claiming to contain
  every required leaf.

For example, keys `[A,B,C]`, offsets `[0,0,1,2]`, and prerequisites `[0,1]` encode
`B requires A` and `C requires B`. A run with roots `[2]` requires the full ordered
closure `[0,1,2]`. `requiredNonsinkOrdinals(schedule, run)` returns that complete
closure in topological leaf order; `requiredNonsinkKeys(schedule, run)` resolves
the same ordinals to copied keys. Queries expand one run at a time. The stored
artifact uses space proportional to the shared DAG and direct roots, even when
many runs share the same long ancestor chain. The readable dump prints this
same key dictionary, immediate prerequisite rows and per-run roots, with the
closure rule stated in the dump; it does not repeat every transitive key for
every run. Schedule verification reconstructs and compares the complete shared
DAG and canonical roots as well as groups/writer order, rejecting forged edges
or roots without materializing all run closures.

Explicit `writerOrder` values are preserved across clock groups: A(clock0),
B(clock1), C(clock0) may require the clock0 group to recur. Groups may not mix
clocks, priority ranks or hoisted/local guard policies. The schedule holds no
duplicate writer operands, Output history plan, nonsink execution operations,
physical layout or chunks. `writerOrder` must be unique within each target state
write group; ops order, symbol spelling and rename/freeze never decide the winning write.

Keep the same externally owned session through pass and emit. Consumers call
`requireSinkSchedule(session, graph)`, which verifies slot type, instance/top/
revision/config and the schedule against current ownership/order/dependencies.
Missing, forged or stale artifacts are rejected. Publication is atomic after
final graph verification; a failed sink pass removes the previous slot for that
design/top. Clearing the session is recoverable by rerunning sink partitioning.

## Checkpoints and reruns

Each completed stage is unified GRH JSON. Owner paths and semantic/configuration
attributes persist; SinkSchedule and emitter data do not. Store/load and clone
preserve graph facts but get a new instance identity. Freeze/reindex, rename,
symbol transfer and any graph mutation invalidate resolved schedules.

Repeating a completed pass with the same configuration verifies and leaves the
graph unchanged; sink partitioning rebuilds its artifact. A changed state-size
threshold requires the Event/Output checkpoint, changed activity options require
the General-split checkpoint, and changed sink options require the nonsink
checkpoint. Failed partially mutated stages are marked invalid and must restart
from a completed checkpoint. Dry runs use a cloned design and isolated session.

## Validation

Run `make test_grhsim_transforms` for foundation, dialect, conversion and
execution-oracle suites. `make test_grhsim_virtual_partitions` or
`make test_grhsim_sink_schedule` adds both R4 suites; `make test_wolvrix` runs
the public regression.
The oracle compares logical outputs, declared-state projections and ordered
task/DPI/random effects over multiple evals and reinitializations. It compares
the sequence of projected state changes while permitting unchanged internal
rounds to disappear after dead-state elimination. R4's candidate
interpreter consumes the actual owners, leaf dependencies and SinkSchedule,
while the reference remains unpartitioned. FourState/Real/String history tests
verify IR/checkpoint contracts; this test interpreter executes the TwoState
Logic subset. Generated C++ ABI, activation and execution are separately
tested by `make test_grhsim_cpu_st_cpp`, frozen observations, HDLBits,
ROB and XS. The [implementation overview](../../../pdocs/grhsim.md)
describes the current execution model and validation boundaries.

The [implementation overview](../../../pdocs/grhsim.md)
describes ownership, sink-order and emitter boundaries. Chunking is
exclusively an emitter function-size option; it is never a virtual partition or
a parameter to these transforms.
