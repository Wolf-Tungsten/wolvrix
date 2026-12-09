# Memory write coalescing

Run `memory-write-coalesce` after GRH write lowering. The pass operates within
each graph and merges indexed writes to the same array register when their
constant masks select disjoint bits and their guards, indices, and events match.

A `grh.registerWriteArrayMaskPort` takes `[enable, indices..., data, mask, events...]`.
The one-bit enable controls the update. The indices select an element or a
subarray prefix, and data and mask each have the width of that selection. Each
mask bit controls the corresponding data bit. The `regSymbol` attribute names the
storage, and `eventEdge` supplies one edge string per event operand. Higher
`writerOrder` wins when active writers overlap.

For a four-bit row, these two writes can share one port:

```text
before
  write(enable, row, {2'b00, data[1:0]}, 4'b0011, clock)  writerOrder=2
  write(enable, row, {data[3:2], 2'b00}, 4'b1100, clock)  writerOrder=5

after
  write(enable, row, data, 4'b1111, clock)                writerOrder=5
```

Each merged group keeps the original port with the highest `writerOrder` and
preserves that port's enable, indices, and ordered event signature. Data is joined
with slices and concatenation to preserve X and Z. Mask holes leave the
corresponding state bits unchanged. Guard equivalence recognizes structurally
identical scalar logic after tracing same-width assignments and bit routing.

Eligibility is checked across every writer to the same array register. The pass
requires masked writes at the same index depth and rejects overlapping bit
positions, dynamic or unknown masks, fills, and unsupported dependencies.
Different indices and events form separate groups. With declared-symbol
preservation enabled, declared write ports remain in place and their masks are
still checked for overlap.

`transform-memory-write-coalesce` verifies the rewritten IR and compares
four-state row updates, including multiple indexed axes, subarray prefixes,
event edges, and competing writer priorities.
