# Accumulate bank

The GrhSIM emitter updates print-only counters in one loop per event. It emits that loop for `kRegisterWritePort` operations carrying `accumulate=true`. The generation pipeline controls whether to produce these ports before scheduling. [Accumulate port operands](../transform/accumulate-sink.md)

## XiangShan single-model builds

`make xs_wolf_grhsim_emit` and `scripts/wolvrix_xs_grhsim.py` enable the bank by default. Lane packing first preserves candidate write data. After simplification and register-to-memory lowering, `accumulate-sink -mode=bank` rewrites eligible counters immediately before activity scheduling. Declared-symbol waveform builds keep the scalar path so intermediate update signals remain observable.

Use `make xs_wolf_grhsim_emit WOLVRIX_XS_GRHSIM_ACCUMULATE_BANK=0` to restore ordinary packing and scalar commits. The Python generation script accepts the same environment variable. The clean-environment baseline driver accepts `--no-accumulate-bank`. All three select the representation when generating a model.

Automatic checkpoint paths for bank-enabled builds use the suffix `_accumulate_bank.json`. Both pre-reg-to-mem and post-stats checkpoints contain ordinary write ports. Resuming an explicitly supplied checkpoint runs the selected lowering on the shapes present in that file. For the full bank, start from RTL or use a checkpoint built with candidates preserved before lane packing.

## Why

An ordinary register costs a load, a compare and a branch at every clock edge, plus a notification of its readers when it changes. A counter that adds its own value changes whenever its increment is non-zero, so its reader, the adder, runs again and produces a new next value, every cycle. For a bank of counters that nothing in the design reads, all of this is avoidable: the update is one addition, and it is cheaper to do it unconditionally than to decide whether to do it.

## Storage

All accumulate registers of a design live in one array, `state_reg_to_mem_grhsim_accumulate_bank_`, one 64-bit row each. The array reuses the array-backed register storage that `reg-to-mem` intents use, so declaration, initialization and state references need no code of their own.

Rows are ordered by event, then by clear condition and clear constant, then by graph order. Rows that share an event form a section; rows of a section that share clear condition and constant form a clear group.

The increment of row `r` is stored in `value_u64_slots_[base + r]`: the increments take a contiguous run of 64-bit value slots in row order, assigned before any other value. The emitter checks this layout after the final storage pass and fails if an increment is not a stored 64-bit value in its slot.

## Update

Each section is emitted once, at the position of its first accumulate port in the commit schedule, under that port's event. The other accumulate ports emit nothing.

```cpp
// Accumulate bank: 8 registers add their increment slots in one pass.
{
    for (std::size_t row = 0; row < 8u; ++row) {
        state_reg_to_mem_grhsim_accumulate_bank_[0u + row] += value_u64_slots_[0u + row];
    }
    if (unlikely((rst) != 0)) {
        for (std::size_t row = 0u; row < 2u; ++row) {
            state_reg_to_mem_grhsim_accumulate_bank_[row] = static_cast<std::uint64_t>(UINT64_C(0));
        }
    }
    // ... one such block per clear group
}
```

Adding first and clearing afterwards is equivalent to `clear ? constant : register + increment`: a cleared row ends at the constant either way. A register that can hold has a gated increment, which is zero whenever it holds.

The increments are ordinary computed values. They stay in the activity mechanism: an increment is recomputed only when its inputs change. Nothing is notified when a bank register changes.

## Reading a bank register

A bank register may only be read by system tasks, directly or through operations marked `accumulateDemand=true`. Because the register changes silently, neither its read port nor these operations are emitted where they are scheduled. Instead every reference to their results expands to an expression over the bank row and stored values, inside the task's condition:

```cpp
if (unlikely(((dump) != 0) && (hot_event_posedge_) && (true))) {
    emit_scalar_format_system_task_direct(..., static_cast<std::uint64_t>(
        (state_reg_to_mem_grhsim_accumulate_bank_[3] + value_u64_slots_[8])), ...);
}
```

Three rules make this safe.

- Operands of on-demand operations are always stored values, even when their producer sits in the same supernode, because the task that reads them may be elsewhere.
- A supernode that uses a value only through accumulate or on-demand operations is not woken when that value changes.
- The emitter rejects a graph in which an on-demand value reaches anything other than another on-demand operation or a task argument.

A task runs in the compute phase, before the commit of the same edge. It therefore sees the register before the update together with the current increment, exactly as it did when the sum was an ordinary computed value.

## Checks

The emitter fails closed, with an error that names the register or operation, when

- an accumulate port is malformed, a bank register is not a plain 64-bit unsigned register or has a second write port;
- an increment is a constant, is shared between ports or is not stored in its slot;
- an on-demand operation is wide, has side effects, or its value escapes to ordinary logic;
- a non-constant clear condition has no clear constant.

`emit-grhsim-accumulate-bank` emits one small design with and without the rewrite and requires both models to print the same text for 3000 cycles of random stimulus.

## Measured effect

On single-core XiangShan with Clang 23 (`-O3 -march=native`), 32,454 registers form one section with two clear groups, and the loop is vectorized 8 wide. Over a 100k-cycle CoreMark window with DiffTest on, walltime falls by 7.83% against the same graph without the rewrite (eight alternating pairs, 95% interval [−8.46%, −7.25%]). Retired instructions per simulated cycle fall by 5.8%. The loop itself accounts for 0.24% of the instructions: a probe build without it runs in the same time.

The printed counter values are unchanged. The order in which separate print tasks run follows the schedule, as it does without the rewrite, so blocks printed by different tasks can swap places.
