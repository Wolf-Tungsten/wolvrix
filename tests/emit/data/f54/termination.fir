FIRRTL version 6.0.0
circuit top :
  public module top :
    input clk : Clock
    input en : UInt<1>
    input fail : UInt<1>
    input stop_now : UInt<1>
    input data : UInt<8>
    output y : UInt<8>
    reg q : UInt<8>, clk
    connect q, data
    connect y, q
    printf(clk, en, "commit-old=%d\n", q)
    assert(clk, UInt<1>(0), fail, "assertion failed")
    stop(clk, stop_now, 7)
    printf(clk, en, "after-terminal=%d\n", q)
