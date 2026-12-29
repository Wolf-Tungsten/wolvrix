#ifndef WOLVRIX_GRHSIM_PACKED_LOGIC_HPP
#define WOLVRIX_GRHSIM_PACKED_LOGIC_HPP

#include <cstdint>

// Low half A, high half A xor B. 00, 11, 01 and 10 encode 0, 1, X and Z.
namespace wolvrix::grhsim_packed {

using Word = std::uint64_t;
enum class Op : unsigned {
    Pack, Value, Mask, Known, Normalize, Invert, Select, Xor, Xnor,
    Equal, Unequal, ReduceAnd, ReduceNand, ReduceOr, ReduceNor, SelectX,
    Add, Sub, Mul, Less, LessEqual, SignedLess, SignedLessEqual, ReduceXor, ReduceXnor, Count
};

constexpr bool outputWidth(Op op) { return op == Op::Pack || op == Op::Select || op == Op::SelectX; }

constexpr Word randomize(unsigned width, Word x, Word bits) {
    const Word low = (Word{1} << width) - 1;
    const auto unknown = x & ~(x >> width) & low;
    const auto random = bits & unknown;
    return (x & ~unknown) | random | (random << width);
}

// Width is the number of logic bits in each of the two halves.
[[gnu::always_inline]] constexpr Word apply(Op op, unsigned width, Word x, Word y = 0, Word z = 0) {
    const Word low = (Word{1} << width) - 1;
    const Word all = low | (low << width);
    const auto mask = [&](Word v) { return (v ^ (v >> width)) & low; };
    const auto mergeX = [&](Word v, Word b) { return (v | b) & ~(b << width); };
    if (op == Op::Pack) return (x & low) | (((x ^ y) & low) << width);
    x &= outputWidth(op) ? 3 : all;
    y &= all;
    z &= all;
    switch (op) {
    case Op::Pack: break;
    case Op::Value: return x & low;
    case Op::Mask: return mask(x);
    case Op::Known: return x & (x >> width);
    case Op::Normalize: return mergeX(x, mask(x));
    case Op::Invert: {
        const auto high = x >> width;
        return (~(x & high) & low) | ((~(x | high) & low) << width);
    }
    case Op::SelectX:
        if (__builtin_expect(x == 1, 0)) return (y & z) | ((y ^ z) & low);
        return x ? y : z;
    case Op::Select:
        if (__builtin_expect(x == 0 || x == 3, 1)) return x ? y : z;
        return mergeX(y, ((y ^ z) & low) | mask(y) | mask(z));
    case Op::Xor:
    case Op::Xnor: return mergeX((x ^ y) ^ (op == Op::Xor ? 0 : all), mask(x) | mask(y));
    case Op::Add:
    case Op::Sub:
    case Op::Mul: {
        if (__builtin_expect((mask(x) | mask(y)) != 0, 0)) return low;
        const Word value = (op == Op::Add ? x + y : op == Op::Sub ? x - y : x * y) & low;
        return value | (value << width);
    }
    case Op::Less:
    case Op::LessEqual:
    case Op::SignedLess:
    case Op::SignedLessEqual: {
        if (__builtin_expect((mask(x) | mask(y)) != 0, 0)) return 1;
        const Word sign = op == Op::SignedLess || op == Op::SignedLessEqual ? Word{1} << (width - 1) : 0;
        const Word a = (x & low) ^ sign, b = (y & low) ^ sign;
        return (op == Op::Less || op == Op::SignedLess ? a < b : a <= b) ? 3 : 0;
    }
    case Op::ReduceXor:
    case Op::ReduceXnor:
        if (mask(x)) return 1;
        return __builtin_parityll(x & low) == (op == Op::ReduceXor) ? 3 : 0;
    case Op::Equal:
    case Op::Unequal: {
        const auto unknown = mask(x) | mask(y);
        const bool different = ((x ^ y) & low & ~unknown) != 0;
        // The low bit means possible, the high bit certain. A known
        // mismatch decides both even when other positions contain X/Z.
        if (op == Op::Equal)
            return Word(!different) | ((Word(!different) & Word(!unknown)) << 1);
        return Word(different) | Word(unknown != 0) | (Word(different) << 1);
    }
    case Op::ReduceAnd:
    case Op::ReduceNand: {
        const bool can = ((x | (x >> width)) & low) == low;
        if (op == Op::ReduceAnd) return Word(can) | (Word(x == all) << 1);
        return Word(x != all) | (Word(!can) << 1);
    }
    case Op::ReduceOr:
    case Op::ReduceNor: {
        const bool one = (x & (x >> width)) != 0;
        if (op == Op::ReduceOr) return Word(x != 0) | (Word(one) << 1);
        return Word(!one) | (Word(x == 0) << 1);
    }
    case Op::Count: break;
    }
    return 0;
}

} // namespace wolvrix::grhsim_packed
#endif
