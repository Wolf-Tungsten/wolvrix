#ifndef WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_LOCAL_BITS_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_LOCAL_BITS_HPP

#include "slang/numeric/SVInt.h"

namespace wolvrix::lib::transform::simplify {

struct KnownBits {
    slang::SVInt zero;
    slang::SVInt one;

    explicit KnownBits(int width) : zero(width, 0, false), one(width, 0, false) {}
    KnownBits(slang::SVInt zero, slang::SVInt one) : zero(std::move(zero)), one(std::move(one)) {}

    static KnownBits constant(slang::SVInt bits) {
        bits.setSigned(false);
        return {~bits, std::move(bits)};
    }

    bool complete() const { return bool((zero | one).reductionAnd()); }
    std::optional<bool> truth() const {
        if (bool(one.reductionOr()))
            return true;
        if (bool(zero.reductionAnd()))
            return false;
        return std::nullopt;
    }

    KnownBits resize(int width, bool sign = false) const {
        if (width <= zero.getBitWidth())
            return {zero.resize(width), one.resize(width)};
        if (sign)
            return {zero.sext(width), one.sext(width)};
        // Extend unsigned values with known zero bits.
        return {~((~zero).zext(width)), one.zext(width)};
    }

    KnownBits slice(int64_t low, int width) const {
        if (low >= zero.getBitWidth() || low <= -static_cast<int64_t>(width))
            return constant(slang::SVInt(width, 0, false));
        const auto size = std::max<int64_t>(zero.getBitWidth(), width);
        const auto extended = resize(size);
        return low >= 0
            ? KnownBits{~((~extended.zero).lshr(low)), extended.one.lshr(low)}.resize(width)
            : KnownBits{~((~extended.zero).shl(-low)), extended.one.shl(-low)}.resize(width);
    }
};

inline slang::SVInt localConstantBits(std::string_view text, int width, bool sign)
{
    const slang::SVInt zero(width, 0, false);
    if (text == "'1")
        return ~zero;
    if (text == "'0" || text == "x" || text == "X" || text == "z" || text == "Z" ||
        text == "?" || text == "'x" || text == "'X" || text == "'z" || text == "'Z")
        return zero;
    auto bits = slang::SVInt::fromString(text);
    bits.setSigned(sign);
    bits = bits.resize(width);
    bits.flattenUnknowns();
    bits.setSigned(false);
    return bits;
}

inline KnownBits localBitwise(core::OperationKind kind, const KnownBits& a, const KnownBits& b)
{
    namespace op = dialect::grh::op;
    if (kind == op::bitAnd)
        return {a.zero | b.zero, a.one & b.one};
    if (kind == op::bitOr)
        return {a.zero & b.zero, a.one | b.one};
    auto different = (a.zero & b.one) | (a.one & b.zero);
    auto equal = (a.zero & b.zero) | (a.one & b.one);
    if (kind == op::bitXnor)
        return {std::move(different), std::move(equal)};
    return {std::move(equal), std::move(different)};
}

} // namespace wolvrix::lib::transform::simplify

#endif
