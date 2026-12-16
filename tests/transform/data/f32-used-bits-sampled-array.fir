FIRRTL version 6.0.0
circuit SyntheticArrayRhs :
  public module SyntheticArrayRhs :
    input clock : Clock
    input enable : UInt<1>
    input data : UInt<2>[8]
    output current0 : UInt<1>
    output rhs0 : UInt<2>
    output current1 : UInt<1>
    output rhs1 : UInt<2>
    output current2 : UInt<1>
    output rhs2 : UInt<2>
    output current3 : UInt<1>
    output rhs3 : UInt<2>
    output current4 : UInt<1>
    output rhs4 : UInt<2>
    output current5 : UInt<1>
    output rhs5 : UInt<2>
    output current6 : UInt<1>
    output rhs6 : UInt<2>
    output current7 : UInt<1>
    output rhs7 : UInt<2>
    wire sampled : UInt<2>[8]
    connect sampled, data
    reg bank : UInt<2>[8], clock
    when enable :
      connect bank[0], sampled[0]
      connect bank[1], sampled[1]
      connect bank[2], sampled[2]
      connect bank[3], sampled[3]
      connect bank[4], sampled[4]
      connect bank[5], sampled[5]
      connect bank[6], sampled[6]
      connect bank[7], sampled[7]
    connect current0, bits(bank[0], 0, 0)
    connect rhs0, sampled[0]
    connect current1, bits(bank[1], 0, 0)
    connect rhs1, sampled[1]
    connect current2, bits(bank[2], 0, 0)
    connect rhs2, sampled[2]
    connect current3, bits(bank[3], 0, 0)
    connect rhs3, sampled[3]
    connect current4, bits(bank[4], 0, 0)
    connect rhs4, sampled[4]
    connect current5, bits(bank[5], 0, 0)
    connect rhs5, sampled[5]
    connect current6, bits(bank[6], 0, 0)
    connect rhs6, sampled[6]
    connect current7, bits(bank[7], 0, 0)
    connect rhs7, sampled[7]
