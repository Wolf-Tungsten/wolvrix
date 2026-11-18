FIRRTL version 6.0.0
circuit F33StateMemory :
  public module F33StateMemory :
    input clock : Clock
    input reset : UInt<1>
    input enable : UInt<1>
    input assertionPredicate : UInt<1>
    input address : UInt<1>
    input data : UInt<8>
    output scalar : UInt<8>
    output arrayValue : UInt<8>
    output asyncValue : UInt<8>
    output delayedValue : UInt<8>
    output changingValue : UInt<8>
    regreset fixed : UInt<8>, clock, reset, UInt<8>(0)
    reg array : UInt<8>[2], clock
    reg changing : UInt<8>, clock
    cmem storage : UInt<8>[2]
    smem delayed : UInt<8>[2]
    write mport writer = storage[address], clock
    write mport delayedWriter = delayed[address], clock
    when enable :
      connect fixed, UInt<8>(0)
      connect array[address], UInt<8>(0)
      connect writer, UInt<8>(0)
      connect delayedWriter, UInt<8>(0)
      connect changing, data
    read mport reader = storage[address], clock
    read mport delayedReader = delayed[address], clock
    connect scalar, fixed
    connect arrayValue, array[address]
    connect asyncValue, reader
    connect delayedValue, delayedReader
    connect changingValue, changing
    assert(clock, UInt<1>(1), UInt<1>(0), "disabled") : disabledAssertion
    assert(clock, assertionPredicate, UInt<1>(1), "dynamic") : dynamicAssertion
    assume(clock, UInt<1>(1), UInt<1>(0), "assumption") : disabledAssumption
    intrinsic(circt_chisel_ifelsefatal<format = "intrinsic-disabled">, clock, UInt<1>(1), UInt<1>(0))
