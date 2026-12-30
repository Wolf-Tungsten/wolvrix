# Simulation on unified GRH

The GRHSIM release uses the Wolvrix design, graph, types and
[JSON format](grh/grh-json-spec.md) throughout. The
[GRHSIM dialect](grh/grhsim-dialect.md) represents events, writes and calls.
The `grhsim-emit` pass writes a two-state C++20 model.

To generate and build the mixed-language accumulator from a GRHSIM source
checkout after installation:

```sh
bin/grhsim --top-module Accumulator --Mdir build/accumulator --backdoor \
    example/Accumulator.fir example/Adder.sv
make -C build/accumulator
```

The output includes `grhsim_Accumulator.hpp`, generated sources, a Makefile
and `manifest.json`. Make builds `libgrhsim_Accumulator.a`. Use Clang with
support for unsigned `_BitInt` for wide logic values.

## Release pipeline

| Stage | Work |
| --- | --- |
| Frontend | Read all sources together, run `xmr-resolve` and flatten with `hier-flatten -sym-protect=stateful`. |
| Simplification | Run the `grhsim-simplify-` passes for two-state conversion, import and normalization. Iterate fold, share, cheapen and state simplification. Annotate decode families with `grhsim-partition-decode` and run `grhsim-simplify-verify`. |
| [Partitioning](grhsim-rules/partition-rules.md) | Run `grhsim-partition-cones`, `coarsen`, `merge` and `verify-events` in the same pass family. The release uses `event-two-layer` with capacity 16. |
| Planning | Plan local rewrites and storage, verify the plan and build the C++ skeleton. |
| [Emission](grhsim-rules/emit-rules.md) | Run `grhsim-emit` to write the planned translation units, model interface, build files and selected side tables. |

See the [rule index](grhsim-rules/README.md) for pass names and options.

## Incremental generation

Use `--cc --incr` with the same output directory across edits. The
launcher owns `.grhsim-incr/` there, including source copies. The cache
is private to a trusted build directory and tool version. It is neither
a portable design format nor a runtime snapshot.

- A single FIRRTL source can reuse a module summary when the circuit
  context, module and direct child declarations match. The frontend solves
  reset constraints again and replays each width inference step only for
  identical incoming widths. A single `modules.pack` holds binary GRH
  records before annotation and linking. Each record checks the resolved
  module and child signatures, including external bindings. The new pack
  copies valid records directly from the old mapping. Graph restoration
  still decodes local value numbers, which start at 1. For example,
  operands `[1, 2]` and result `[3]` refer to the first,
  second and third values created in the **new** graph. The reader adjusts
  FIRRTL line numbers, applies current annotations and relinks instances.
- In private two-state builds, eligible FIRRTL modules can share anonymous
  pure expressions before saving the graph. In `or(not(data), not(data))`,
  for example, the two occurrences of `not(data)` can use one result.
  Operand order, logical type and semantic attributes must match. Known
  scalar literals can be shared. Only the first flat fold can count a shared
  known literal as a single-use input. After global sharing the normal
  profitability check applies again. Unknown literals, ports, named results
  and state are excluded from local sharing. This does not enable dead-node
  pruning on mixed inputs. Tracing, coverage, snapshots and explicit
  simplification statistics bypass this extension.
- The first global sharing pass can reuse a compact table of candidate
  representatives after flattening and folding. Register names align old
  operation ordinals with the current graph. A proposed match must still
  be earlier in the same topological level and pass the normal expression
  equivalence and protection checks. Misses use the ordinary lookup.
- On Unix the reader maps source copies, module graphs and candidate
  tables read-only. No live pointers or allocator state are serialized.
  The launcher validates contents before reuse. A changed design still
  goes through global verification, partitioning, planning and emission.

## Python and checkpoints

The release launcher keeps the verified event schedule in memory. A staged
pipeline can also save a v2 partition checkpoint.
Given a checkpoint for a graph named `top`, rebuild the local plan, layout
and skeleton in one session before writing the model.

```python
import wolvrix

with wolvrix.Session() as session:
    session.read_json_file("ptmp/partition.json", out_design="design.main")

    def run(name, *options):
        session.run_pass(name, design="design.main", args=["-top=top", *options])
        if not session.history()[-1]["success"]:
            raise RuntimeError(f"{name} failed")

    layout = ["-dispatch=gsim-byte", "-elide-perf-counters=1"]
    run("grhsim-partition-local")
    run("grhsim-partition-shape", *layout, "-backdoor=1")
    run("grhsim-partition-verify-plan")
    run("grhsim-partition-skeleton", *layout)
    run("grhsim-emit", "-output=ptmp/model", "-backdoor=1")
```

State access is optional. Omit `-backdoor=1` from both shape planning and
emission for the default model.

## Running a model

Construct `GrhSIM_Accumulator`, call `init()`, drive the input members and
call `eval()` for each clock level. For a rising-edge clock, evaluate the
low level first to establish the initial history. Each call samples the inputs once,
propagates events and state updates to convergence, then publishes outputs.
See the [scheduling model](grhsim-rules/scheduling-model.md) for event
eligibility and update order. Use `dumpState(stream)` for a state listing.
The launcher can also enable FST tracing with `--trace-fst` and checkpointing
of the running model with `--snapshot`.

With `--backdoor`, look up the hierarchical path and state ID in the same
model's `backdoor-index.tsv`. After `eval()` returns successfully, use
`backdoor_read_logic` and `backdoor_write_logic` for logic states or the
corresponding `_real` and `_string` methods for those types. Logic buffers
hold `uint64_t` words, least significant word first per element. The last
array dimension varies fastest. For example, a `[2, 3]` array of 130-bit
elements takes 18 words. A successful write marks all activity dirty and
preserves edge history. Call `eval()` again to update the outputs.

## Validation

Run the example and smoke tests from a GRHSIM source checkout:

```sh
make py_install
make example test-topology test-trace
```
