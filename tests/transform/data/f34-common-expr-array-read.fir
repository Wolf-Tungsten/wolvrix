FIRRTL version 6.0.0
circuit Top :
  module Storage :
    input clock : Clock
    input tag : UInt<8>
    input index : UInt<1>
    input data : UInt<8>
    output checks : UInt<7>
    reg entries : { vmid : UInt<8> }[2], clock
    connect entries[0].vmid, data
    connect entries[1].vmid, UInt<8>(52)
    node _w_hit_vec_vmid_hit_T = eq(entries[0].vmid, tag)
    node _hitVec_hit_vmid_hit_T = eq(entries[0].vmid, tag)
    node _hitVec_hit_vmid_hit_T_96 = eq(entries[0].vmid, tag)
    node sameIndex3 = eq(entries[0].vmid, tag)
    node sameIndex4 = eq(entries[0].vmid, tag)
    node otherIndex = eq(entries[1].vmid, tag)
    node dynamicIndex = eq(entries[index].vmid, tag)
    connect checks, cat(_w_hit_vec_vmid_hit_T, _hitVec_hit_vmid_hit_T, _hitVec_hit_vmid_hit_T_96, sameIndex3, sameIndex4, otherIndex, dynamicIndex)
  module Top :
    input clock : Clock
    input tag : UInt<8>
    input index : UInt<1>
    output left : UInt<7>
    output right : UInt<7>
    inst a of Storage
    inst b of Storage
    connect a.clock, clock
    connect b.clock, clock
    connect a.tag, tag
    connect b.tag, tag
    connect a.index, index
    connect b.index, index
    connect a.data, UInt<8>(18)
    connect b.data, UInt<8>(86)
    connect left, a.checks
    connect right, b.checks
