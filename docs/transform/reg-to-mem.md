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

A recovered memory write has operands `[enable, address, data, mask, event...]`. For example, when writing at address `a`, the predicate `!(validB && addrB == r)` becomes `!(validB && addrB == a)` under the write's row/domain guard. A conflict may disappear in ordered mode if, under that writer's common enable, its conflict list equals the raw hits of **every** higher-priority writer and there are no other conflicts. Otherwise ordered mode keeps the explicit conflict tests and uses the original mux arm order, with priority zero for the outermost arm. In unordered mode the retry requires proof that enabled writes to the same row are mutually exclusive.

### Group diagnostics

For each visited group the report includes the consolidated rejection detail and, where applicable, the first blocking row and branch. `blockers` identifies relevant input values by role, value index, root operation kind and direct operand kinds. A value without a producer is labeled `source`. In the equality flags of a family mismatch, zero identifies a differing component. `regular_match` gives the second matcher's result, including `not_attempted` and `matched`. `normalized_match` records the optional retry separately. A failed retry with further detail includes `normalized_detail` and `normalized_blockers`.

Decoded candidates discarded during overlap resolution get extra records with `outcome="decoded_write_overlap"`, their original write-port inventory and the IDs of the previously admitted groups claiming their rows in `overlapping_groups`. Their group IDs start after the visited groups, and records may precede the owning groups in the file. Exclude these additional records when totaling register activity.
