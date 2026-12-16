FIRRTL version 6.0.0
circuit F31PrunedSelectedStateConcat :
  module F31PrunedSelectedStateConcat :
    input clk : Clock
    input data : UInt<8>[2]
    input index : UInt<1>
    input live : UInt<8>
    output out : UInt<8>
    output keepState : UInt<8>
    reg r : UInt<8>[2], clk
    connect r, data
    node packed = cat(r[0], live)
    connect out, bits(packed, 7, 0)
    connect keepState, r[index]
