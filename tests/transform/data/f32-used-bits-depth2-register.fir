FIRRTL version 6.0.0
circuit top :
  public module top :
    input clock : Clock
    input enable : UInt<1>
    input address : UInt<1>
    input data : UInt<8>
    output out : UInt<3>
    reg bank : UInt<8>[2], clock
    when enable :
      connect bank[address], data
    connect out, bits(bank[address], 2, 0)
