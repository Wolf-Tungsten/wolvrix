FIRRTL version 6.0.0
circuit top :
  public module top :
    input clk : Clock
    input gate : UInt<1>
    input a : UInt<8>
    input b : UInt<8>
    input c : UInt<8>
    input d : UInt<8>
    output out : UInt<8>
    reg q : UInt<8>, clk
    node cond = and(gate, bits(q, 0, 0))
    node chainA = xor(q, a)
    node chainB = xor(chainA, b)
    node fanoutA = xor(chainB, c)
    node fanoutB = xor(chainB, d)
    wire branchA : UInt<8>
    wire branchB : UInt<8>
    wire branchC : UInt<8>
    when cond :
      connect branchA, fanoutA
      connect branchB, fanoutB
      connect branchC, a
    else :
      connect branchA, a
      connect branchB, b
      connect branchC, b
    connect q, xor(xor(branchA, branchB), branchC)
    connect out, q
