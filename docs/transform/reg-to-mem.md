# reg-to-mem

`reg-to-mem` recovers rank-one state declarations from groups of scalar
`grh.registerDecl` operations. It searches for `grh.arrayCreate` and
`grh.concat` over scalar register reads. A distinct-row concatenation needs
an indexed slice, a shared operand read, or a shared packed result. Repeated
layouts and edge padding can also establish a group. Register names do not
establish group membership.

Each element must have the same complete logic type as its declaration.
The default group size is at least four distinct declarations. The pass
selects larger groups first when candidates overlap. For the same member
set, it prefers the layout with more proven direct lookups. It preserves
declared symbols when requested by the pass context, protects unresolved XMR
targets, and skips groups with unsupported state users, declaration metadata,
banked writes, or nonconstant initializers.

For declarations `r0` through `r3` of type `logic[7:0]`, the following
array construction and concatenation describe the same bits.

```text
%a = grh.arrayCreate %r0_read, %r1_read, %r2_read, %r3_read
%p = grh.concat %r3_read, %r2_read, %r1_read, %r0_read
```

The replacement declaration has width 32 and shape `[4]`. Row zero stores
the original `r0` value in bits 7 through 0. Exact packed views remain whole
state reads. A lookup can become an indexed state read when its unsigned
index is proven in range and any bit offset multiplication or shift can
represent the full offset. Other slices and packed layouts retain their
operations and consume the equivalent state bits.

The pass rewrites a read of `r0` as an indexed read with operand `[0]`.
It rewrites a masked write with operands `[enable, data, mask, events...]`
as an indexed masked write with operands
`[enable, 0, data, mask, events...]`. An unmasked write has the same
layout without the mask. Scalar fill ports become unmasked indexed
writes. The event-edge list stays attached to the same operation.
Writers on each row retain their relative `writerOrder`, with the
largest order winning on overlapping bits. Orders are made unique
across all rows. Explicit scalar initializers become row fills. Rows
without explicit initialization use the declaration's logic-domain default.
