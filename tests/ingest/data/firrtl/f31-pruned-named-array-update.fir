FIRRTL version 6.0.0
circuit F31PrunedNamedCombArrayUpdate :
  module F31PrunedNamedCombArrayUpdate :
    input base : UInt<8>[2]
    input index : UInt<1>
    input early : UInt<8>
    input late : UInt<8>
    output out : UInt<8>
    wire staging : UInt<8>[2]
    connect staging, base
    connect staging[index], early
    connect staging[1], late
    connect out, staging[1]
