FIRRTL version 6.0.0
circuit top :
  public module top :
    input a : UInt<8>
    input b : UInt<8>
    input choose : UInt<1>
    input index : UInt<3>
    output low : UInt<3>
    output high : UInt<2>
    output selected : UInt<3>
    wire bank : UInt<8>[4]
    connect bank[0], a
    connect bank[1], b
    connect bank[2], not(a)
    connect bank[3], not(b)
    connect bank[index], a
    node sameArms = mux(choose, not(a), not(a))
    node combined = or(sameArms, b)
    connect low, bits(combined, 2, 0)
    connect high, bits(combined, 7, 6)
    connect selected, bits(bank[1], 2, 0)
