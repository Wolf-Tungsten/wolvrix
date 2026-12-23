# Simulation on unified GRH

The GRHSIM release uses the Wolvrix design, graph, types and
[JSON format](grh/grh-json-spec.md) throughout. The
[GRHSIM dialect](grh/grhsim-dialect.md) represents events, writes and calls.
The `grhsim-emit` pass writes a two-state C++20 model.

For example, with the release launcher on `PATH`, run these commands from
the playground root to generate and build the mixed-language accumulator.

```sh
grhsim --top-module Accumulator --Mdir ptmp/accumulator --backdoor \
    grhsim-release/example/Accumulator.fir grhsim-release/example/Adder.sv
make -C ptmp/accumulator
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

## Python and checkpoints

The release launcher keeps the verified event schedule in memory. The
playground's staged pipeline can also save a v2 partition checkpoint.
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

Run the relevant Make targets from the playground root.

```sh
make test_wolvrix
make test_grhsim_emit_entry test_grhsim_emit_runtime
make check_grhsim_rules
make -C grhsim-release py_install
make -C scripts/grhsim/release-tests test
```
