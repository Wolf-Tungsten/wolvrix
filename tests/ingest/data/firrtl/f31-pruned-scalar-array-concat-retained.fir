FIRRTL version 6.0.0
circuit F31PrunedScalarArrayConcatRetained :
  module F31PrunedScalarArrayConcatRetainedLeaf :
    input immWire : UInt<21>
    output out : UInt<8>
    output keptBits : UInt<1>[21]
    wire immBits : UInt<1>[21]
    connect immBits[0], bits(immWire, 0, 0)
    connect immBits[1], bits(immWire, 1, 1)
    connect immBits[2], bits(immWire, 2, 2)
    connect immBits[3], bits(immWire, 3, 3)
    connect immBits[4], bits(immWire, 4, 4)
    connect immBits[5], bits(immWire, 5, 5)
    connect immBits[6], bits(immWire, 6, 6)
    connect immBits[7], bits(immWire, 7, 7)
    connect immBits[8], bits(immWire, 8, 8)
    connect immBits[9], bits(immWire, 9, 9)
    connect immBits[10], bits(immWire, 10, 10)
    connect immBits[11], bits(immWire, 11, 11)
    connect immBits[12], bits(immWire, 12, 12)
    connect immBits[13], bits(immWire, 13, 13)
    connect immBits[14], bits(immWire, 14, 14)
    connect immBits[15], bits(immWire, 15, 15)
    connect immBits[16], bits(immWire, 16, 16)
    connect immBits[17], bits(immWire, 17, 17)
    connect immBits[18], bits(immWire, 18, 18)
    connect immBits[19], bits(immWire, 19, 19)
    connect immBits[20], bits(immWire, 20, 20)
    node packed = cat(immBits[20], immBits[19], immBits[18], immBits[17], immBits[16], immBits[15], immBits[14], immBits[13], immBits[12], immBits[11], immBits[10], immBits[9], immBits[8], immBits[7], immBits[6], immBits[5], immBits[4], immBits[3], immBits[2], immBits[1], immBits[0])
    connect out, bits(packed, 7, 0)
    connect keptBits, immBits
  module F31PrunedScalarArrayConcatRetained :
    input immWire : UInt<21>
    output out : UInt<8>
    output keptBits : UInt<1>[21]
    inst child of F31PrunedScalarArrayConcatRetainedLeaf
    connect child.immWire, immWire
    connect out, child.out
    connect keptBits, child.keptBits
