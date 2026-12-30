FIRRTL version 6.0.0
circuit top :
  layer Verification, bind :
    layer Assert, inline :
  layer Diag, inline :
  module monitor :
    input clk : Clock
    input en : UInt<1>
    printf(clk, en, "MON@{{HierarchicalModuleName}}\n")
  module leaf :
    input clk : Clock
    input en : UInt<1>
    input fail : UInt<1>
    input data : UInt<8>
    printf(clk, en, "LEAF@{{HierarchicalModuleName}} lit=\{{HierarchicalModuleName}} bs=\\{{HierarchicalModuleName}} d=%0d x=%0x\n", data, data)
    printf(clk, en, "PLAIN=%d\n", data)
    layerblock Verification :
      layerblock Assert :
        printf(clk, en, "LAYER@{{HierarchicalModuleName}} v=%d\n", data)
        intrinsic(circt_chisel_ifelsefatal<format="FATAL@{{HierarchicalModuleName}} code=%d",label="chisel3_builtin">, clk, UInt<1>(0), fail, data)
  module mid :
    input clk : Clock
    input en : UInt<1>
    input fail : UInt<1>
    input data : UInt<8>
    inst u0 of leaf
    inst u1 of leaf
    connect u0.clk, clk
    connect u0.en, en
    connect u0.fail, UInt<1>(0)
    connect u0.data, data
    connect u1.clk, clk
    connect u1.en, en
    connect u1.fail, fail
    connect u1.data, data
    layerblock Verification :
      inst mon of monitor
      connect mon.clk, clk
      connect mon.en, en
      printf(clk, en, "MID@{{HierarchicalModuleName}}\n")
  public module top :
    input clk : Clock
    input en : UInt<1>
    input fail : UInt<1>
    input data : UInt<8>
    printf(clk, en, "TOP@{{HierarchicalModuleName}}\n")
    layerblock Diag :
      printf(clk, en, "TOP_DIAG@{{HierarchicalModuleName}}\n")
    inst m0 of mid
    inst m1 of mid
    connect m0.clk, clk
    connect m0.en, en
    connect m0.fail, UInt<1>(0)
    connect m0.data, data
    connect m1.clk, clk
    connect m1.en, en
    connect m1.fail, fail
    connect m1.data, data
