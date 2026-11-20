# `accumulate-sink`

`accumulate-sink` finds registers that only accumulate and are only printed, and optionally rewrites them. The single-model XiangShan GrhSIM pipeline runs it in `bank` mode by default with waveforms off. Calling the pass directly without a mode selects `audit`.

## What is recognized

A register is an accumulate sink when all of the following hold.

- It has one write port with an all-ones mask and at least one event.
- Its next value is a tree of `kMux` operations whose leaves are the register itself (hold), a constant, or exactly one `kAdd` of the register and an increment. The tree has at most `maxLeaves` leaves.
- The increment, the update condition and every mux select are independent of the register.
- Starting from its read ports and following pure combinational operations, the register value reaches only its own write data and system task operands. It reaches no output, no other state, no DPI call. At most `maxConeOps` operations are followed.

A register whose value also decides whether a task runs (operand 0 of a `kSystemTask`) is reported with `"condition": true` and never rewritten.

Example, in the shape that generated performance counters have:

```text
next  = !reset ? (clean ? 64'h0 : counter + increment) : 64'h0
write = kRegisterWritePort(1'b1, next, 64'hffff_ffff_ffff_ffff, clock)   // posedge
task  = kSystemTask(dump, format, counter + increment, clock)            // posedge
```

Here the leaves are `clean → 0`, `!clean → counter + increment` and `reset → 0`.

## Modes

| Mode | Effect |
| --- | --- |
| `audit` | Reports the sinks. The graph is not changed. Default. |
| `drop` | Removes the registers and their update logic. Tasks stay and print zero for them. This changes what the design prints; it exists to measure how much the sinks cost. |
| `bank` | Rewrites each write port into an accumulate port, see below. Behaviour is unchanged. |

Options: `-mode=audit|drop|bank`, `-report=<path>` writes a JSON report with the counts, the rejected shapes and one entry per sink.

## Bank mode

Bank mode is meant to run last, after `simplify` and `reg-to-mem` and right before `activity-schedule`. Ordinary passes treat a write port as `if (cond) register = data` and would misread an accumulate port.

Bank mode accepts plain unsigned 64-bit registers with the same constant at every clear leaf. Registers already assigned to `reg-to-mem` storage, and registers observed by final or eventless tasks, use ordinary writes.

### Accumulate port

The write port keeps its kind and operand count. Its operands change meaning, and it gains two attributes.

| | Ordinary write port | Accumulate port |
| --- | --- | --- |
| operand 0 | update condition | clear condition, 1 bit |
| operand 1 | next value | increment, 64 bit, a value used by this port only |
| operand 2 | mask | mask, all ones |
| operands 3.. | events | events |
| `accumulate` | absent | `true` |
| `accumulateClear` | absent | literal of the clear constant, empty when the clear condition is constant false |

At its event the register becomes `clear ? constant : register + increment`. No reader is notified.

For the example above the rewrite produces:

```text
clear     = !(!reset & !clean)
increment = kAssign(increment)        // a value of its own
write     = kRegisterWritePort(clear, increment, ones, clock)
            accumulate=true, accumulateClear="64'h0"
```

The increment is gated only when the register can hold, that is when neither the accumulate leaf nor a constant leaf is selected. With a hold arm `enable ? counter + step : counter` under reset:

```text
clear     = reset
increment = (!reset & enable) ? step : 64'h0
```

Without a hold state gating is unnecessary: whenever the register is not cleared, it accumulates.

After simplification a write enable often has the form `update = other | gate`, where `gate` selects the accumulate leaf. The increment is gated by `gate`. If all other leaves clear, the clear condition is `other & !gate`. A truth table can prove `other` and `gate` disjoint, reducing the clear condition to `other`. With an explicit hold leaf, the clear condition also tests whether a clear leaf was selected.

### On-demand operations

Operations between the register and a task argument are marked `accumulateDemand=true`. In the example that is the `kAdd` that computes `counter + increment` for the task. Such an operation must be evaluated where the task uses it: the register changes without notifying anyone, so a stored result would be stale. Supported kinds are `kAssign`, `kAdd`, `kSub` and unsigned `kDiv` on values of at most 64 bits; a register that would need anything else stays ordinary.

The rest of the old next-value logic loses its users and is removed, followed by one `dead-code-elim` run.

## Consumers

- `comb-lane-pack -skip-accumulate-sinks true` leaves the write data of these registers unpacked, so that bank mode can still recognize them after simplification.
- The GrhSIM emitter stores accumulate registers in one array and updates them in one loop per event, see `docs/emit/grhsim-accumulate-bank.md`.
