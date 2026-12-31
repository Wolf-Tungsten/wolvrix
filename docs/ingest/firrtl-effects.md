# FIRRTL effects, layers, probes, and annotations

The FIRRTL 6.0.0 frontend rejects unsupported active semantics and publishes no
partial design. Module linking, external SV binding and Python FIRRTL options
are described in [mixed ingestion](mixed.md). Parser support is broader than
executable support.

## Clocked effects

Effects use ordinary GRH `grh.systemTask` operands
`[condition, argument0, ..., argumentN, clock]`, with
`eventEdge=["posedge"]`, `procKind="always"` and `hasTiming=true`. Arguments
sample old state. Source ordering is retained through the existing scheduler.
The condition includes enclosing when guards.

The base GRH printf format remains an ordinary String constant operand.
GRHSIM routes `write` with `firrtl.effectKind="printf"` to stderr, matching
firtool's `$fwrite(32'h80000002, ...)`. For example, `printf(clk,en,"x=%d",x)`
writes `x=7` to stderr without a newline when `en` is true and `x` is 7
at the rising edge. Cover hits and native SystemVerilog `$write` use stdout.
Simulation conversion can move a direct constant into the task's
[`grhsim.literalFormat`](../grh/grhsim-dialect.md#tasks-functions-and-dpi)
attribute before partitioning, preserving the frontend/SV operand contract.

| FIRRTL | Task | Condition and arguments |
| --- | --- | --- |
| printf | write | guard & enable; format String and argument values. |
| stop | finish | guard & enable; exit code truncated to 32 bits. |
| assert/assume | fatal | guard & enable & !predicate; severity 1, format, arguments. |
| circt_chisel_ifelsefatal | fatal | Clock/predicate/enable operands; required string format, optional string label; no result type. |
| cover | write | guard & enable & predicate; literal hit comment with escaped percent signs. |

For example `assert(clk,good,en,"bad=%d",value)` yields condition `en & !good`,
arguments `[1,"bad=%d",value]` and event `clk`. `firrtl.effectKind`,
`firrtl.effectLabel`, and the integer operation attribute `firrtl.line` retain
provenance. `firrtl.line` is the 1-based line of the originating FIRRTL
statement, matching GSIM's `lineno` field and its `ASSERT_<line>`,
`PRINTF_<line>`, and `STOP_<line>` special-node names. The attribute is copied
by graph transforms and is serialized with ordinary operation attributes.
Assume behaves as
assert in simulation. Cover produces a hit trace and a frontend warning that no
formal coverage model is generated.

Supported placeholders are `%b/%c/%d/%x/%%` (with optional decimal width
modifiers on `%b/%d/%x`, mapping `x` to the existing hexadecimal formatter),
`{{HierarchicalModuleName}}`, and the literal `\{{` escape.
`{{HierarchicalModuleName}}` lowers to `%m` on the enclosing module's task, so
flattening attaches each instance's relative path without inserting `bind` or
`inline` layer names (while preserving real module instances nested inside
layers). Argument count and ground hardware types are checked. Unknown
formats, `{{SimulationTime}}` and other special substitutions, fprintf/fflush,
unknown intrinsics, force/release, property/class execution and enum/match
lowering fail explicitly. These are outside the frozen target's required
executable construct matrix. Finish/fatal terminates before later effects.
Cross-clock/module ordering is unspecified by FIRRTL.

## Layers and probes

```cpp
request.firrtl.enabledLayers = {"Verification.Assert"};
```

By default no layers are selected. Exact paths select the named layer and
its ancestors. A trailing `.*` also selects all descendants of that layer.
For example, `Verification.*` selects both `Verification.Assert` and
`Verification.DiffTest` when declared, leaving `VerificationExtra` disabled.
An empty layerblock has no effects. Unknown paths, incorrectly nested blocks and
unselected module enablelayer requirements fail. The exact list persists as
`firrtl.enabledLayers`. Only selected blocks are lowered. Inactive colored Probe
leaves and their module-level definitions are elided together. For example,
`define p = child.p` disappears when the destination `p` belongs to an unselected
layer. The elided probe needs no driver for width inference.
Reading an inactive probe from active logic still fails.
Active blocks cannot drive hardware outside the declaration
layer, except Probe definitions with matching color. Nodes, memories, mports,
wires and registers retain declaration layers.

Probe/RWProbe represent passive hardware views. A `read` can select fields and
indices, as in `read(gateway.control).rst` and `read(gateway.steps)[1]`.
Abstract Reset payloads participate in hierarchical reset inference. Bundle
fields flatten and Vectors retain shape. This standalone simulation view does
not settle the cross-language Probe ABI; lowered interface signatures retain
Probe/RWProbe and require ABI resolution. Definitions use `define`, never
connect (including within aggregates), and remain unconditional inside when
blocks. Invalidate skips Probe leaves and cannot replace a definition. Every local/output leaf or array
slot needs exactly one definition. Missing/overlapping definitions, dynamic
destinations, incompatible element types and read-only sources for RWProbe fail.
Layer colors constrain reads and definitions. Input probes come from the
environment. Force/release is rejected rather than silently losing source writes.

## Annotations and external references

The parser lexically validates annotation JSON. Executable reads decode one
record at a time with source locations and strict class/field schemas. Fields
are strings unless indicated for Chisel 6. Unknown classes, extra or missing
fields, and wrong field types fail.

| Class suffix | Additional fields | Treatment |
| --- | --- | --- |
| firrtl.transforms.DedupGroupAnnotation | group | Preserve optimization provenance; functional logic remains authoritative. |
| firrtl.transforms.NoDedupAnnotation | none | Preserve the module record; distinct external implementations remain separate. |
| firrtl.transforms.DontTouchAnnotation | none | Anchor resolved declarations/fields; array selection anchors its containing array. |
| firrtl.passes.wiring.SourceAnnotation | pin | Supply one local source per embedded wiring group. |
| firrtl.passes.wiring.SinkAnnotation | pin | Route the named source to each matching local sink. |
| firrtl.passes.InlineAnnotation | none | Preserve optimization provenance; flattening uses the ordinary pass. |
| circt.FullResetAnnotation | resetType | For `async` or `sync`, target a module-level port, wire or node, constrain abstract `Reset` in hierarchical reset inference, inject zero resets on reset-less registers, fold synchronous `regreset` under async full reset, and propagate the reset port into non-excluded child hierarchies. |
| sifive.enterprise.firrtl.FullAsyncResetAnnotation | none | Deprecated alias of `circt.FullResetAnnotation` with `resetType="async"`. |
| circt.ExcludeFromFullResetAnnotation | none | Exclude a target module or instance path from inheriting a parent full-reset domain. |
| sifive.enterprise.firrtl.IgnoreFullAsyncResetAnnotation | none | Deprecated alias of `circt.ExcludeFromFullResetAnnotation`. |
| chisel3.util.experimental.decode.DecodeTableAnnotation | truthTable,minimizedTable | Preserve decoder provenance; do not resynthesize the existing logic. |
| firrtl.transforms.BlackBoxInlineAnno | name,text | Require extmodule; feed reachable inline SV implementations to slang. |
| firrtl.transforms.BlackBoxPathAnno | path | Resolve a reachable SV source path. |
| firrtl.transforms.BlackBoxResourceAnno | resourceId | Resolve a source under explicit resource roots. |

For FIRRTL 3.3.0, embedded Chisel 6 annotations may use `Circuit.Module` and
`Circuit.Module.port.field`. Resolution treats these as `~Circuit|Module` and
`~Circuit|Module>port.field` while retaining the original JSON. Additional
metadata covers `chisel3.experimental.EnumAnnotations$EnumComponentAnnotation`
(`enumTypeName`), `EnumVecAnnotation` (`typeName` and `fields` as a list of
string paths), and `EnumDefAnnotation` (`typeName` and `definition` mapping
names to unsigned integer values). The targetless enum definition is stored
on the circuit's top module. `sifive.enterprise.firrtl.NestedPrefixModulesAnnotation`
records `prefix` and the boolean `inclusive` for downstream naming. Graph
identity and simulation use the original FIRRTL module names.

XSAI's Chisel 6 release flow also emits two targetless FIRRTL 3.3.0 records,
`xiangshan.transforms.DisableAllPrintAnnotation` and
`xiangshan.transforms.RemoveAssertAnnotation`. Each contains only `class`.
Ingest preserves the embedded JSON on the top module. XSAI runs PrintControl
before serialization, so ingest leaves any remaining FIRRTL effects intact.

All other records require class and target. Circuit/module targets are checked.
Hierarchical DontTouch is currently rejected; unresolved direct targets fail.
Register targets anchor the state operation; its read result can use a generated
value name. Aggregate targets anchor each surviving field declaration.
Zero-width leaves and direct node targets in unselected layerblocks resolve
through `firrtl.elidedLeaves`. Their annotations remain recorded without
creating executable values or anchors. Metadata
retains `firrtl.annotationCounts`, selected `firrtl.annotations`, and
`firrtl.pendingExternalAnnotations` and `firrtl.boundExternalAnnotations` separating
unused and linked original blackbox JSON. Unicode
escapes and surrogate pairs are decoded. Unknown initialization/randomization
annotations are not discarded.

Selected instances resolve through the shared mixed linker. Instance operations
also carry `firrtl.line`, the line of the FIRRTL `inst` statement, for matching
external-module boundary nodes. A missing external
implementation fails without publishing a design. Pending payload metadata does
not constitute completed SV binding.

## Embedded BoringUtils wiring

A nonempty `pin` groups one source and one or more sinks in the same circuit.
The order of the annotations is immaterial. A local `target` names the circuit
(optional before `|`), the module and a component, optionally followed by
bundle fields and constant vector indices. For example, these records select
the second element of `payload.data` and drive the first element of `bus`.

```json
[
  {"class":"firrtl.passes.wiring.SourceAnnotation","target":"~top|Producer>payload.data[1]","pin":"request"},
  {"class":"firrtl.passes.wiring.SinkAnnotation","target":"~top|Consumer>bus[0]","pin":"request"}
]
```

Suppose `top` contains instances `p` of `Producer` and `c` of `Consumer`,
and each selected element is a four-bit UInt. The equivalent additions to
the three modules are shown below. Generated names are internal.

```firrtl
; Producer
output _wiring_0 : UInt<4>
connect _wiring_0, payload.data[1]
; top
connect c._wiring_0, p._wiring_0
; Consumer
input _wiring_0 : UInt<4>
connect bus[0], _wiring_0
```

The indexer plans routes through the lowest common ancestor before interface
inference. It shares a port across sinks on the same route. Generated connects
follow the original statements, so the selected sink overrides its default
and other vector elements keep their drivers. A sink must be a writable wire,
register or port. Both endpoints must have compatible passive types and equal
leaf widths. The reader rejects missing or duplicate sources, missing sinks,
overlapping destinations and ambiguous instance paths. Targets with explicit
instance paths and wiring records in external annotation files are unsupported.
The source bytes and annotation locations are preserved.

## Validation

```sh
make test_firrtl_effects
make test_firrtl_target
```

Compiled drivers check exact output, old-state sampling, edge/enable behavior,
repeated eval, order, hit traces and process termination. Syntax/semantic tests
cover Probe aggregates/arrays/aliases, layer selection/boundaries, annotation
preservation and located rejection. Target validation executes original
JtagBypassChain with Verification.Assert enabled, legal traces and an illegal
combination that must terminate. Models live under
`build/artifacts/firrtl-effects/` and `firrtl-target/`.
