FIRRTL version 6.0.0
circuit Top :
  module Child :
    input source : UInt<1>[2]
    input index : UInt<1>
    input gate : UInt<1>
    output bits : UInt<5>
    node arrayBit = and(source[index], gate)
    node first = not(arrayBit)
    node second = not(arrayBit)
    node third = not(arrayBit)
    node fourth = not(arrayBit)
    node fifth = not(arrayBit)
    connect bits, cat(first, cat(second, cat(third, cat(fourth, fifth))))
  module Top :
    input source : UInt<1>[2]
    input index : UInt<1>
    input gate : UInt<1>
    output left : UInt<5>
    output right : UInt<5>
    inst ld of Child
    inst st of Child
    connect ld.source[0], source[0]
    connect ld.source[1], source[1]
    connect st.source[0], source[0]
    connect st.source[1], source[1]
    connect ld.index, index
    connect st.index, index
    connect ld.gate, gate
    connect st.gate, gate
    connect left, ld.bits
    connect right, st.bits
