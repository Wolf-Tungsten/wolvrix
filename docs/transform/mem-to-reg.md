# mem-to-reg

`mem-to-reg` replaces a rank-1 `grh.registerDecl` of shape `[N]` with
`N` scalar declarations. Each row has the leaf width and the original kind,
domain, and signedness. The rows are named `<symbol>$row$0` through
`<symbol>$row$<N-1>`. The pass appends `$m2r$1`, `$m2r$2`, and so on to
resolve name collisions.

Run the pass after resolving cross-module references. It accepts rank-1
declarations with fully indexed ports and broadcast fills. It warns and leaves
a selected declaration and its ports intact if it encounters a higher rank, a
partial index, a whole-array port, or a row count above the limit. Graphs with
a SemanticTree are outside the pass input contract.

## Options

| Option | Behavior |
| --- | --- |
| `-row-limit N` | Maximum eligible row count, inclusive. The default is 32. |
| `-memory-symbol NAME` | Select an exact declaration symbol. Repeat the option to select multiple symbols. With no selection, the pass considers every shaped declaration. |
| `-strict-init` | Require explicit literal initialization with known bits. |
| `-no-strict-init` | Allow implicit defaults, four-state literals, and random steps. This is the default. |

Both modes skip arrays initialized with `Readmem`, as in the legacy pass.
Scalar declarations have no file-backed initializer. A packed `Constant`
projects the low leaf-width bits to row 0, the next leaf-width bits to row 1,
and so on. A `Fill` becomes a scalar `Constant` on each row in its range.
A `Random` or random `Fill` becomes a scalar `Random` on each row in its
range, carrying its optional seed. Each row retains the original step order.
Rows with no applicable steps retain the declaration type's implicit default.

```python
session.run_pass("mem-to-reg", design="design.main", row_limit=2,
                 strict_init=False, memory_symbols=["mem", "another_mem"])
```

## Ports

| Input port | Operands in order | Output |
| --- | --- | --- |
| `registerReadArrayPort` | `index` (row address) | A scalar result selected from `registerReadPort()` for each row. Each read has no operands and returns that row's value. |
| `registerWriteArrayPort` | `en` (one-bit update enable), `index` (row address), `data` (one leaf value), `events...` (trigger signals) | One `registerWritePort(row_en, data, events...)` per row. |
| `registerWriteArrayMaskPort` | `en`, `index`, `data`, `mask` (one bit per data bit), `events...` | One `registerWriteMaskPort(row_en, data, mask, events...)` per row. |
| `registerFillPort` | `en`, `data` (one leaf value to broadcast), `events...` | One `registerWritePort(en, data, events...)` per row. |

Each indexed `row_en` is `en & (index == row)`. The generated writes preserve
the original `eventEdge` list, which supplies one edge per event signal, and
`writerOrder`. On each row, the higher order takes precedence for any bits
enabled by multiple writers.

The GRH array-read contract leaves out-of-range values implementation-defined.
This pass uses the legacy zero fallback for a known out-of-range index. The
decoder uses four-state equality for four-state addresses, so an X or Z index
can produce an unknown read result. A known out-of-range index enables no
indexed writes.

## Example

Before, `mem` has two eight-bit rows. The mask chooses the individual bits to
update at the rising edge of `clk`.

```text
@mem = grh.registerDecl() {width=16, isSigned=false, shape=[2]}
%out = grh.registerReadArrayPort(%index) {regSymbol="mem"}
grh.registerWriteArrayMaskPort(%en, %index, %data, %mask, %clk)
    {regSymbol="mem", eventEdge=["posedge"], writerOrder=4}
```

After, each row has a whole-register read and a masked write. The constants
`%i0` and `%i1` hold addresses 0 and 1 with the index type. `%zero8` is
the eight-bit zero fallback.

```text
@mem$row$0 = grh.registerDecl() {width=8, isSigned=false}
@mem$row$1 = grh.registerDecl() {width=8, isSigned=false}
%r0 = grh.registerReadPort() {regSymbol="mem$row$0"}
%r1 = grh.registerReadPort() {regSymbol="mem$row$1"}
%hit0 = grh.eq(%index, %i0)
%hit1 = grh.eq(%index, %i1)
%tail = grh.mux(%hit1, %r1, %zero8)
%out = grh.mux(%hit0, %r0, %tail)
%en0 = grh.bitAnd(%en, %hit0)
%en1 = grh.bitAnd(%en, %hit1)
grh.registerWriteMaskPort(%en0, %data, %mask, %clk)
    {regSymbol="mem$row$0", eventEdge=["posedge"], writerOrder=4}
grh.registerWriteMaskPort(%en1, %data, %mask, %clk)
    {regSymbol="mem$row$1", eventEdge=["posedge"], writerOrder=4}
```
