FIRRTL version 6.0.0
circuit top :%[[
  {"class":"sifive.enterprise.firrtl.FullAsyncResetAnnotation","target":"~|Arb>reset"},
  {"class":"circt.FullResetAnnotation","target":"~|AsyncDom>late_rst","resetType":"async"},
  {"class":"circt.FullResetAnnotation","target":"~|SyncDom>srst","resetType":"sync"},
  {"class":"circt.ExcludeFromFullResetAnnotation","target":"~|Excluded"},
  {"class":"sifive.enterprise.firrtl.IgnoreFullAsyncResetAnnotation","target":"~|Ignored"},
  {"class":"circt.ExcludeFromFullResetAnnotation","target":"~|AsyncDom/skip:Shared"}
]]
  module Arb :
    input clk : Clock
    input reset : Reset
    input d : UInt<2>
    output q : UInt<2>
    reg last : UInt<2>, clk
    connect last, d
    connect q, last
  module Shared :
    input clk : Clock
    input d : UInt<8>
    output q : UInt<8>
    reg r : UInt<8>, clk
    connect r, d
    connect q, r
  module Excluded :
    input clk : Clock
    input d : UInt<8>
    output q : UInt<8>
    reg r : UInt<8>, clk
    connect r, d
    connect q, r
  module Ignored :
    input clk : Clock
    input d : UInt<8>
    output q : UInt<8>
    reg r : UInt<8>, clk
    connect r, d
    connect q, r
  module SyncChild :
    input clk : Clock
    input d : UInt<8>
    output q : UInt<8>
    reg r : UInt<8>, clk
    connect r, d
    connect q, r
  module AsyncDom :
    input clk : Clock
    input arst : AsyncReset
    input arst2 : AsyncReset
    input srst : UInt<1>
    input d : UInt<8>
    output agg_q : UInt<8>
    output fold_q : UInt<8>
    output keep_q : UInt<8>
    output in_q : UInt<8>
    output skip_q : UInt<8>
    output excl_q : UInt<8>
    output ign_q : UInt<8>
    reg agg : {u : UInt<4>, s : SInt<4>, z : UInt<0>}[2], clk
    connect agg[0].u, bits(d, 3, 0)
    connect agg[0].s, asSInt(bits(d, 7, 4))
    connect agg[1].u, bits(d, 3, 0)
    connect agg[1].s, asSInt(bits(d, 7, 4))
    connect agg_q, cat(asUInt(agg[1].s), agg[0].u)
    regreset fold : UInt<8>, clk, srst, UInt<8>(5)
    connect fold, d
    connect fold_q, fold
    regreset keep : UInt<8>, clk, arst2, UInt<8>(9)
    connect keep, d
    connect keep_q, keep
    inst sh of Shared
    connect sh.clk, clk
    connect sh.d, d
    connect in_q, sh.q
    inst skip of Shared
    connect skip.clk, clk
    connect skip.d, d
    connect skip_q, skip.q
    inst ex of Excluded
    connect ex.clk, clk
    connect ex.d, d
    connect excl_q, ex.q
    inst ig of Ignored
    connect ig.clk, clk
    connect ig.d, d
    connect ign_q, ig.q
    node late_rst = arst
  module SyncDom :
    input clk : Clock
    input srst : Reset
    input srst2 : UInt<1>
    input d : UInt<8>
    output child_q : UInt<8>
    output keep_q : UInt<8>
    inst child of SyncChild
    connect child.clk, clk
    connect child.d, d
    connect child_q, child.q
    regreset keep : UInt<8>, clk, srst2, UInt<8>(11)
    connect keep, d
    connect keep_q, keep
  public module top :
    input clk : Clock
    input arst1 : AsyncReset
    input arst2 : AsyncReset
    input srst : UInt<1>
    input srst2 : UInt<1>
    input d : UInt<8>
    output arb1 : UInt<2>
    output arb2 : UInt<2>
    output agg : UInt<8>
    output fold : UInt<8>
    output keep_a : UInt<8>
    output sh_in : UInt<8>
    output sh_skip : UInt<8>
    output sh_out : UInt<8>
    output excl : UInt<8>
    output ign : UInt<8>
    output sync_c : UInt<8>
    output keep_s : UInt<8>
    inst a1 of Arb
    connect a1.clk, clk
    connect a1.reset, arst1
    connect a1.d, bits(d, 1, 0)
    connect arb1, a1.q
    inst a2 of Arb
    connect a2.clk, clk
    connect a2.reset, arst2
    connect a2.d, bits(d, 3, 2)
    connect arb2, a2.q
    inst adom of AsyncDom
    connect adom.clk, clk
    connect adom.arst, arst1
    connect adom.arst2, arst2
    connect adom.srst, srst
    connect adom.d, d
    connect agg, adom.agg_q
    connect fold, adom.fold_q
    connect keep_a, adom.keep_q
    connect sh_in, adom.in_q
    connect sh_skip, adom.skip_q
    connect excl, adom.excl_q
    connect ign, adom.ign_q
    inst out of Shared
    connect out.clk, clk
    connect out.d, d
    connect sh_out, out.q
    inst sdom of SyncDom
    connect sdom.clk, clk
    connect sdom.srst, srst
    connect sdom.srst2, srst2
    connect sdom.d, d
    connect sync_c, sdom.child_q
    connect keep_s, sdom.keep_q
