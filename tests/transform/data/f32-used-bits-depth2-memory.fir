FIRRTL version 6.0.0
circuit top :
  public module top :
    input clock : Clock
    input enable : UInt<1>
    input address : UInt<1>
    input data : UInt<8>
    output out : UInt<3>
    cmem bank : UInt<8>[2]
    write mport writer = bank[address], clock
    when enable :
      connect writer, data
    read mport reader = bank[address], clock
    connect out, bits(reader, 2, 0)
