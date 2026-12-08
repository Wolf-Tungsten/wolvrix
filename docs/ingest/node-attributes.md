# FIRRTL node attributes

`ingest/node_attributes.hpp` defines optional source associations on ordinary
GRH ops. Associations provide source provenance for diagnostics and rewrite tracking.

| Attribute | Type | Meaning |
| --- | --- | --- |
| `firrtl.node.members` | string[] | Direct source-node associations for this op |
| `firrtl.node.roots` | string[] | Optional source-result associations still mapped accurately |
| `firrtl.node.rootResults` | int[] | Corresponding zero-based result indices |
| `firrtl.node.origins` | string[] | Diagnostic history |

A key is canonical JSON
`[sourceUnit,circuit,module,instancePath,nodeName,fieldPath]`; paths are arrays.
Flattening qualifies keys and inventories with actual instance path components.
Bundle leaves have distinct fields; Vectors retain LogicalType shape. No raw
entity IDs are persisted in the associations.

For `node n = and(eq(a,b),or(c,d))`, eq takes `[a,b]`, or takes `[c,d]`, and and
takes their results. All three start with member N; only and has root `(N,0)`.
Referencing n does not recursively label its upstream ops. After ordinary CSE
of `xor(and(a,b),c)` and `or(and(a,b),d)`, the shared and can have `{N1,N2}`;
xor/or each retain their own member.

## Optimization transparency

Functional CSE signatures exclude source node attributes. Constant and alias
propagation, mux recovery, write normalization and DCE preserve the constraints
of types, state, effects and declarations.

Equivalent ops union direct associations. New/replaced ops inherit bounded
associations from ops involved in the rewrite. Roots move only with an exact
result mapping; otherwise they are dropped. `redirectRoots` never creates an
op/value. Folding a node to an input does not require an assign carrier; a real
declaration/port view can still require one under unannotated rules.

`write` sorts/deduplicates sets and caps each op at 64 members, 64 roots and
64 origins. Exceeding any cap clears optional attrs and increments
`firrtl.nodeHintDegraded`, without rejecting the functional rewrite. No upstream
provenance closure is built. `inspect` checks attribute names and types,
canonical/sorted/unique keys, paired root arrays and result bounds. Missing
roots, duplicate source roots and partial or nonconvex regions are valid.
Malformed association data is a verifier error.

`scanAttributeErrors` performs the same validation and returns the complete
ordered diagnostic list without building `inspect`'s node/member/root census.
`redundant-elim` uses this validation entry point. `copyQualified` borrows source
associations, builds final instance-qualified keys with a shared
`QualificationContext`, and moves the normalized vectors into the clone.
Result positions must match the source; no borrowed data survives target mutation.

## Inventory and retention

Graphs opt in to retention tracking by carrying `firrtl.nodeInventory`, a
possibly empty list of canonical keys. FIRRTL ingest and hierarchy flattening
carry semantic partitions through `SemanticTree`.
`firrtl.nodeEliminated` records source roots deleted by DCE.
`firrtl.nodeRetention` reports roots,
dead/constant/alias/shared/fragment identities, missing roots and key bytes.
Missing identities are diagnostic and never keep computation alive or fail a
legal optimization. Categories overlap.

Playground validation targets: `test_firrtl_node_attributes`,
`test_wolvrix`. Transparency tests optimize annotated and stripped copies of
one graph and compare normalized functional structure and sharing.
`inspect_firrtl_node_retention` reports SemanticTree counts, checkpoint bytes,
and operation counts through GRH preprocessing. The metadata-stripped copy is
used to measure serialization size.
