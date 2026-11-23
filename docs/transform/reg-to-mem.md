# Recovering scalar register storage

`reg-to-mem` discovers candidate arrays from read-side anchors and, when true merging and decoded-write storage are enabled, from the address decoders on register write ports. A register write carries its update condition, next value, bit mask and clock/event operands in that order. The decoded-write search considers registers with one such port. It flattens the OR in the update condition, matches guards that decode the same row and groups rows by compatible write families. Candidate rows must be contiguous. Existing array groups take precedence over overlapping decoded-write candidates. True merging still checks the reads, write data, masks, event edges and priority conditions.

`min_decoded_write_alternatives` sets an inclusive lower bound on both the number of update terms and the number of matched guard terms per row. It accepts positive integers and defaults to 64. For example, with three matched terms and one additional reset term, a minimum of four passes the update-size check and fails the matched-guard check. `min_element_count` independently controls the minimum number of rows per array.

```python
session.run_pass("reg-to-mem", design="design.main", ordered_writes=True,
                 min_decoded_write_alternatives=8, group_report="groups.jsonl")
```

The native flags are `-min-decoded-write-alternatives N` and `-group-report PATH`. Omitting the path disables the report. The profile log gives counts for matched rows and families, contiguous groups before overlap resolution (`stage=discover_anchors`), admitted groups (`stage=group_anchors`) and successful true merges (`graph_done`).

The JSON Lines report contains one object per visited candidate group. The following example has two rows and two source write ports.

```json
{"graph":"top","group":1,"members":2,"decoded_write":false,"outcome":"no_true_match","consolidated_reject":"mux_chain","writes":[[51,"w0","r0"],[63,"w1","r1"]]}
```

Each write is `[input operation index, operation symbol, destination register symbol]` in the input graph. These identities also appear for groups whose original writes the pass erased. Group numbers are local to a graph and start at one. `decoded_write` identifies how discovery found the group. `outcome` describes the true-merge attempt. An unsuccessful true merge can still produce intent annotations. `consolidated_reject` gives the consolidated matcher’s first rejection or the empty string. A later regular matcher can still convert that group.

A later reload or scheduling pass may renumber operations. To attribute activity, use the operation and destination symbols as exact identities within the corresponding graph and build, then read that build’s numeric counters.

### Negated address conflicts

`normalize_write_conflicts=True` (native `-normalize-write-conflicts`) enables an additional match after both the consolidated and regular matchers fail. By default it is off. Candidates must have matching address, payload, mask and event family across rows, with a mismatch in common guard terms.

For a row `r`, a condition such as `!(hit_A(r) || hit_B(r))` can be represented as two conflicts. Every alternative must decode the same row with a single address equality and retain all its other AND terms. This proof also accepts a compound hit with no separate narrow selector. If any alternative fails, the whole negation stays in the common predicate and still has to match across rows. The transform compares address identity separately from enable identity when comparing conflicts.

A recovered memory write has operands `[enable, address, data, mask, event...]`. For example, when writing at address `a`, the predicate `!(validB && addrB == r)` becomes `!(validB && addrB == a)` under the write's row/domain guard. All consolidated matches check the identities of conflict addresses and enables before replacing explicit predicates with an ordered write. Under each writer's common enable, its conflicts must match the raw hits of every higher-priority writer exactly. Otherwise each external inhibition remains in the write guard. When simultaneous writes can produce different results, ordered mode preserves the source mux order and unordered mode leaves the scalar registers in place. Writers with identical data and mask may share an unordered memory.

If normalization still finds different common terms across rows, the matcher checks for one-bit negations shared by every row's update expression. It follows assignments and one-bit AND/OR nodes and intersects the negated value IDs across rows. For example, `!(mode == 0 && busy)` can occur verbatim in every row even though its constant also matches row zero. The retry keeps that whole predicate wherever a write arm uses it. Each corresponding arm must still agree across rows on its common terms, address, payload, mask, events and conflicts. Reset exclusion and mux priority use the same checks as the first normalization attempt.

The optional JSONL field `shared_predicate_retry` reports `matched` or the structural rejection reason for this extra attempt. A failure with details has its own `shared_reject_row`, `shared_reject_branch`, `shared_detail` and `shared_blockers` where available. The ordered-write decision appears in `normalized_match`.

### Boolean mux write guards

`prove_mux_write_guards=True` (native flag `-prove-mux-write-guards`) opts into a bounded two-state proof for groups rejected at a priority guard. It requires ordered writes and a single scalar write per row with matching masks and clock events. A reduced ordered binary decision diagram represents each address comparison as “address equals the current row” and other one-bit inputs by value identity. The first row supplies a candidate. With exactly one address matching, its write enable must reduce to a conjunction of literals and its active data must select a single payload. The union of these port hits must equal the original update enable. At each priority level the selected port must yield the original mux data for every remaining collision. Every subsequent row must have the same enable and payload conditions after substituting its own row number.

For example, the low-priority port in `highHit ? highData : lowData` may be enabled by `lane ? 0 : (lowAddr == row && lowValid)`. A successful proof emits the low memory write with address `lowAddr`, enable `!lane && lowValid` and the array bounds check. A simultaneous high write wins. The report records `boolean_mux_priority` for a successful proof. Unsupported expressions and proof-budget exhaustion leave the group on its existing path.

### Shared write guards

The opt-in pass argument `share_write_guards=True` (native flag `-share-write-guards`) shares pure operations created for regular write enables within one graph. After replacing reads, the pass compares operation kind, result width and signedness, literal and operand identities in producer order. Equality, logical AND and logical OR accept either operand order. Two recovered arrays can share an address-range check when their addresses and row ranges coincide. Each write retains its destination, data, mask, events and priority. The profile reports created and merged guard-operation counts before scheduling.

### Group diagnostics

For each visited group the report includes the consolidated rejection detail and, where applicable, the first blocking row and branch. `blockers` identifies relevant input values by role, value index, root operation kind and direct operand kinds. A value without a producer is labeled `source`. In the equality flags of a family mismatch, zero identifies a differing component. `regular_match` gives the second matcher's result, including `not_attempted` and `matched`. `normalized_match` records the optional retry separately. A failed retry with further detail includes `normalized_detail` and `normalized_blockers`.

Decoded candidates discarded during overlap resolution get extra records with `outcome="decoded_write_overlap"`, their original write-port inventory and the IDs of the previously admitted groups claiming their rows in `overlapping_groups`. Their group IDs start after the visited groups, and records may precede the owning groups in the file. Exclude these additional records when totaling register activity.
