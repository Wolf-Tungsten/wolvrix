FIRRTL version 6.0.0
circuit top :
  public module top :
    input clk : Clock
    input en0 : UInt<1>
    input en1 : UInt<1>
    input a0 : UInt<2>
    input a1 : UInt<2>
    input read0 : UInt<2>
    input read1 : UInt<2>
    input d00 : UInt<32>
    input d01 : UInt<32>
    input d02 : UInt<32>
    input d10 : UInt<32>
    input d11 : UInt<32>
    input d12 : UInt<32>
    input mask0 : UInt<3>
    input mask1 : UInt<3>
    output old00 : UInt<32>
    output old01 : UInt<32>
    output old02 : UInt<32>
    output old10 : UInt<32>
    output old11 : UInt<32>
    output old12 : UInt<32>
    output one : UInt<8>
    mem m :
      data-type => UInt<32>[3]
      depth => 3
      reader => r0
      reader => r1
      writer => w0
      writer => w1
      read-latency => 1
      write-latency => 1
      read-under-write => old
    connect m.r0.clk, clk
    connect m.r0.en, UInt<1>(1)
    connect m.r0.addr, read0
    connect m.r1.clk, clk
    connect m.r1.en, UInt<1>(1)
    connect m.r1.addr, read1
    connect m.w0.clk, clk
    connect m.w0.en, en0
    connect m.w0.addr, a0
    connect m.w0.data[0], d00
    connect m.w0.data[1], d01
    connect m.w0.data[2], d02
    connect m.w0.mask[0], bits(mask0, 0, 0)
    connect m.w0.mask[1], bits(mask0, 1, 1)
    connect m.w0.mask[2], bits(mask0, 2, 2)
    connect m.w1.clk, clk
    connect m.w1.en, en1
    connect m.w1.addr, a1
    connect m.w1.data[0], d10
    connect m.w1.data[1], d11
    connect m.w1.data[2], d12
    connect m.w1.mask[0], bits(mask1, 0, 0)
    connect m.w1.mask[1], bits(mask1, 1, 1)
    connect m.w1.mask[2], bits(mask1, 2, 2)
    connect old00, m.r0.data[0]
    connect old01, m.r0.data[1]
    connect old02, m.r0.data[2]
    connect old10, m.r1.data[0]
    connect old11, m.r1.data[1]
    connect old12, m.r1.data[2]
    cmem single : UInt<8>[1]
    read mport peek = single[UInt<1>(0)], clk
    when en0 :
      write mport put = single[UInt<1>(0)], clk
      connect put, bits(d00, 7, 0)
    connect one, peek
