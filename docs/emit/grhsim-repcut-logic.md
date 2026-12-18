# Common logic in GrhSIM RepCut units

Set the package attribute `repcut_dedup_logic=1` to simplify the private
two-state simulation graph. The default is off. Probe hooks always disable
this rewrite to preserve the correspondence between operations and counters.
Copy propagation, when enabled, runs first. Accumulate banking and the
activity scheduler consume the simplified graph.

The emitter visits the clone once in operation order. For each eligible
operation, it can replace the result with an operand of the same type,
width and signedness, or reuse an earlier expression. The original design
and port bindings remain intact.

* For AND and OR with two equal operands, keep the operand. For a mux
  with operands (condition, true value, false value), identical data arms
  replace the mux. A one-element concatenation, a full-width slice starting
  at bit zero, a one-bit AND, OR or XOR reduction, and two matching bitwise
  inversions can also forward their input.
* Compare only pure logic operations with at most three operands.
  The key includes the operator, result shape and operand identities.
  Matching operand shapes permit sorting the inputs of commutative
  operations. Logical AND, OR and NOT share bitwise keys only when every
  input and the result are one bit. The rewrite makes no inference about
  constant X or Z bits.
* For a static slice, the sole operand is the input vector. The inclusive
  low and high bit positions must lie within the vector and agree with
  the result width. For example, two reads of bits 62 through 66 of the
  same 129-bit value share a five-bit result. A read of bits 61 through 65
  has a different key.
* Keep port results, storage-intent producers and their direct consumers.
  Skip other attributes, state operations, DPI calls and system tasks.
  Each unit reports separate counts for identities and duplicate expressions.

The dedicated `emit-grhsim-repcut-logic` test checks the rewrites and their
guards. The RepCut package test also checks probe byte identity and the
original graph after emission.
