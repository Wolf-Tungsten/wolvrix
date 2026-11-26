FIRRTL version 6.0.0
circuit DecodeAliases :
  module DecodeAliases :
    input clock : Clock
    input update : UInt<1>
    input inputVec : UInt<4>
    input index : UInt<1>
    input illegal : UInt<1>
    output selected : UInt<4>
    reg latchedInst : { exceptionVec : UInt<1>[4] }, clock
    when update :
      connect latchedInst.exceptionVec[0], bits(inputVec, 0, 0)
      connect latchedInst.exceptionVec[1], bits(inputVec, 1, 1)
      connect latchedInst.exceptionVec[2], bits(inputVec, 2, 2)
      connect latchedInst.exceptionVec[3], bits(inputVec, 3, 3)
    wire csBundle : { exceptionVec : UInt<1>[4] }[2]
    wire fixedDecodedInst : { exceptionVec : UInt<1>[4] }[2]
    wire uopsSeq : { exceptionVec : UInt<1>[4] }[2]
    connect csBundle[0], latchedInst
    node overridden = or(latchedInst.exceptionVec[2], illegal)
    connect csBundle[0].exceptionVec[2], overridden
    connect csBundle[1], latchedInst
    connect fixedDecodedInst, csBundle
    connect uopsSeq[0], fixedDecodedInst[0]
    connect uopsSeq[1], fixedDecodedInst[1]
    wire decoded : { exceptionVec : UInt<1>[4] }
    connect decoded, uopsSeq[index]
    connect selected, cat(decoded.exceptionVec[3], decoded.exceptionVec[2], decoded.exceptionVec[1], decoded.exceptionVec[0])
