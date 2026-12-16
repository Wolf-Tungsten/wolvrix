FIRRTL version 6.0.0
circuit F30SplitProjections :
  module F30SplitProjections :
    input clk : Clock
    input rowData : UInt<4>[3]
    input wholeData : UInt<4>[3][2]
    input index : UInt<2>
    input patch : UInt<1>
    input data : UInt<4>
    output fixed : UInt<4>
    output updated : UInt<4>[3]
    output state : UInt<4>[3][2]
    output stateRow : UInt<4>[3]
    output wholeState : UInt<4>[3][2]
    wire source : UInt<4>[3][2]
    connect source[0][0], UInt<4>(1)
    connect source[0][1], UInt<4>(2)
    connect source[0][2], UInt<4>(3)
    connect source[1][0], UInt<4>(4)
    connect source[1][1], UInt<4>(5)
    connect source[1][2], UInt<4>(6)
    node alias = source[1]
    wire target : UInt<4>[3]
    connect target, alias
    connect target[index], data
    connect fixed, alias[1]
    connect updated, target
    reg r : UInt<4>[3][2], clk
    connect r[0], rowData
    connect r[1][0], UInt<4>(6)
    connect r[1][1], UInt<4>(7)
    connect r[1][2], UInt<4>(8)
    when patch :
      connect r[0][2], data
    connect state, r
    connect stateRow, r[0]
    reg q : UInt<4>[3][2], clk
    connect q, wholeData
    when patch :
      connect q[1], rowData
      connect q[1][1], data
    connect wholeState, q
