FIRRTL version 6.0.0
circuit top :
  public module top :
    input clk : Clock
    input arst : AsyncReset
    input wholeEn : UInt<1>
    input staticEn : UInt<1>
    input dynamicEn : UInt<1>
    input idx : UInt<3>
    input wholeData : UInt<4>[1]
    input dynamicData : UInt<4>
    output wholeOut : UInt<4>[1]
    output staticOut : UInt<4>
    output dynamicOut : UInt<4>
    output memOut : UInt<4>
    wire resetData : UInt<4>[1]
    connect resetData[0], UInt<4>(6)
    regreset r : UInt<4>[1], clk, arst, resetData
    when wholeEn : connect r, wholeData
    when staticEn : connect r[0], UInt<4>(9)
    when dynamicEn : connect r[idx], dynamicData
    connect wholeOut, r
    connect staticOut, r[0]
    connect dynamicOut, r[idx]
    mem m :
      data-type => UInt<4>
      depth => 1
      readwriter => p
      read-latency => 0
      write-latency => 1
      read-under-write => new
    connect m.p.addr, UInt<0>(0)
    connect m.p.clk, clk
    connect m.p.en, UInt<1>(1)
    connect m.p.wmode, dynamicEn
    connect m.p.wdata, dynamicData
    connect m.p.wmask, UInt<1>(1)
    connect memOut, m.p.rdata
