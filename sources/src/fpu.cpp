// Software floating point with the NaN, rounding and flag rules of the ARMv7-M FPU.
#include "fpu.h"

#include <algorithm>
#include <bit>

namespace fpu
{
namespace
{
using Wide = unsigned __int128;
constexpr uint32_t kSign = 0x80000000, kInfinity = 0x7F800000, kQuiet = 0x400000, kNan = 0x7FC00000;

int topBit(Wide v)
{
    uint64_t hi = (uint64_t)(v >> 64);
    return hi ? 127 - std::countl_zero(hi) : 63 - std::countl_zero((uint64_t)v);
}

// A finite number: mantissa * 2^exponent
struct Number
{
    uint32_t sign;
    uint32_t mantissa;
    int exponent;
};
Number unpack(uint32_t v)
{
    uint32_t e = v >> 23 & 255, m = v & 0x7FFFFF;
    return { v & kSign, e ? m | 0x800000 : m, (int)(e ? e : 1) - 150 };
}

uint32_t flushInput(uint32_t v, uint32_t& fpscr)
{
    if ((fpscr & kFlushToZero) && !(v & kInfinity) && (v & 0x7FFFFF))
    {
        fpscr |= kInputDenormal;
        return v & kSign;
    }
    return v;
}

bool isSignalling(uint32_t v) { return isNan(v) && !(v & kQuiet); }
bool isInfinite(uint32_t v) { return (v & ~kSign) == kInfinity; }
bool isZero(uint32_t v) { return !(v & ~kSign); }

uint32_t invalid(uint32_t& fpscr)
{
    fpscr |= kInvalid;
    return kNan;
}

// Picks the result when there are NaNs: signalling ones first, then by position.
template<int N>
bool pickNan(const uint32_t (&v)[N], uint32_t& fpscr, uint32_t& result)
{
    const uint32_t* found = std::find_if(v, v + N, isSignalling);
    if (found != v + N)
        fpscr |= kInvalid;
    else if ((found = std::find_if(v, v + N, isNan)) == v + N)
        return false;
    result = (fpscr & kDefaultNan) ? kNan : *found | kQuiet;
    return true;
}

// Divides by 2^shift and rounds to an integer.
Wide roundShift(Wide v, int shift, bool negative, uint32_t mode, bool& inexact)
{
    inexact = false;
    if (shift <= 0)
        return v << -shift;
    Wide whole = shift > 127 ? 0 : v >> shift;
    Wide rest = shift > 127 ? v : v & (((Wide)1 << shift) - 1);
    if (!rest)
        return whole;
    inexact = true;
    Wide half = shift > 127 ? ~(Wide)0 : (Wide)1 << (shift - 1);
    switch (mode)
    {
        case 0: return whole + (rest > half || (rest == half && (whole & 1)));
        case 1: return whole + !negative; // towards plus infinity
        case 2: return whole + negative;  // towards minus infinity
        default: return whole;
    }
}
bool overflowsToInfinity(bool negative, uint32_t mode) { return mode == 0 || mode == (negative ? 2u : 1u); }

// Rounds a number that is not zero to single precision.
uint32_t pack(uint32_t sign, Wide mantissa, int exponent, uint32_t& fpscr, uint32_t mode)
{
    int top = exponent + topBit(mantissa);
    bool tiny = top < -126, inexact;
    if (tiny && (fpscr & kFlushToZero))
    {
        fpscr |= kUnderflow;
        return sign;
    }
    int lowest = std::max(top, -126) - 23; // weight of the last bit
    uint32_t m = (uint32_t)roundShift(mantissa, lowest - exponent, sign, mode, inexact);
    if (inexact)
        fpscr |= kInexact | (tiny ? (uint32_t)kUnderflow : 0);
    // Rounding up may carry into the exponent, which is just right.
    uint64_t bits = m < 0x800000 ? m : ((uint64_t)(lowest + 150) << 23) + (m - 0x800000);
    if (bits >= kInfinity)
    {
        fpscr |= kOverflow | kInexact;
        return sign | (overflowsToInfinity(sign, mode) ? kInfinity : kInfinity - 1);
    }
    return sign | (uint32_t)bits;
}
uint32_t pack(uint32_t sign, Wide mantissa, int exponent, uint32_t& fpscr)
{
    return pack(sign, mantissa, exponent, fpscr, fpscr >> 22 & 3);
}

// Exact sum of two finite numbers, rounded once
uint32_t sum(uint32_t signA, uint64_t a, int expA, uint32_t signB, uint64_t b, int expB, uint32_t& fpscr)
{
    uint32_t zeroSign = (fpscr >> 22 & 3) == 2 ? kSign : 0;
    if (!a && !b)
        return signA == signB ? signA : zeroSign;
    if (!a)
        return pack(signB, b, expB, fpscr);
    if (!b)
        return pack(signA, a, expA, fpscr);
    if (expA + topBit(a) < expB + topBit(b))
    {
        std::swap(a, b);
        std::swap(expA, expB);
        std::swap(signA, signB);
    }
    // The larger one goes to the top; the bits the other one loses are collected in its last bit.
    int up = 120 - topBit(a);
    Wide x = (Wide)a << up, y = b;
    int shift = expB - (expA - up);
    if (shift >= 0)
        y <<= shift;
    else if (shift <= -64)
        y = 1;
    else
        y = (y >> -shift) | ((y & (((Wide)1 << -shift) - 1)) != 0);
    Wide total = signA == signB ? x + y : x > y ? x - y : y - x;
    if (!total)
        return zeroSign;
    if (signA != signB && y > x)
        signA = signB;
    return pack(signA, total, expA - up, fpscr);
}
} // namespace

uint32_t add(uint32_t a, uint32_t b, uint32_t& fpscr)
{
    a = flushInput(a, fpscr);
    b = flushInput(b, fpscr);
    uint32_t result;
    if (pickNan({ a, b }, fpscr, result))
        return result;
    if (isInfinite(a))
        return isInfinite(b) && a != b ? invalid(fpscr) : a;
    if (isInfinite(b))
        return b;
    Number x = unpack(a), y = unpack(b);
    return sum(x.sign, x.mantissa, x.exponent, y.sign, y.mantissa, y.exponent, fpscr);
}

uint32_t mul(uint32_t a, uint32_t b, uint32_t& fpscr)
{
    a = flushInput(a, fpscr);
    b = flushInput(b, fpscr);
    uint32_t result, sign = (a ^ b) & kSign;
    if (pickNan({ a, b }, fpscr, result))
        return result;
    if (isInfinite(a) || isInfinite(b))
        return isZero(a) || isZero(b) ? invalid(fpscr) : sign | kInfinity;
    if (isZero(a) || isZero(b))
        return sign;
    Number x = unpack(a), y = unpack(b);
    return pack(sign, (uint64_t)x.mantissa * y.mantissa, x.exponent + y.exponent, fpscr);
}

uint32_t div(uint32_t a, uint32_t b, uint32_t& fpscr)
{
    a = flushInput(a, fpscr);
    b = flushInput(b, fpscr);
    uint32_t result, sign = (a ^ b) & kSign;
    if (pickNan({ a, b }, fpscr, result))
        return result;
    if (isInfinite(a))
        return isInfinite(b) ? invalid(fpscr) : sign | kInfinity;
    if (isInfinite(b))
        return sign;
    if (isZero(b))
    {
        if (isZero(a))
            return invalid(fpscr);
        fpscr |= kDivideByZero;
        return sign | kInfinity;
    }
    if (isZero(a))
        return sign;
    Number x = unpack(a), y = unpack(b);
    Wide n = (Wide)x.mantissa << 64;
    Wide q = n / y.mantissa;
    return pack(sign, q << 1 | (n % y.mantissa != 0), x.exponent - y.exponent - 65, fpscr);
}

uint32_t sqrt(uint32_t a, uint32_t& fpscr)
{
    a = flushInput(a, fpscr);
    uint32_t result;
    if (pickNan({ a }, fpscr, result))
        return result;
    if (isZero(a))
        return a;
    if (a & kSign)
        return invalid(fpscr);
    if (isInfinite(a))
        return a;
    Number x = unpack(a);
    int up = 61 - topBit(x.mantissa);
    if ((x.exponent - up) & 1)
        up--;
    uint64_t n = (uint64_t)x.mantissa << up, root = 0;
    for (uint64_t bit = 1ull << 31; bit; bit >>= 1)
        if ((root | bit) * (root | bit) <= n)
            root |= bit;
    return pack(0, (Wide)root << 1 | (root * root != n), (x.exponent - up) / 2 - 1, fpscr);
}

uint32_t mulAdd(uint32_t addend, uint32_t a, uint32_t b, uint32_t& fpscr)
{
    addend = flushInput(addend, fpscr);
    a = flushInput(a, fpscr);
    b = flushInput(b, fpscr);
    bool noProduct = (isInfinite(a) && isZero(b)) || (isZero(a) && isInfinite(b));
    uint32_t result;
    if (pickNan({ addend, a, b }, fpscr, result))
        return noProduct && isNan(addend) && !isSignalling(addend) ? invalid(fpscr) : result;
    if (noProduct)
        return invalid(fpscr);
    uint32_t sign = (a ^ b) & kSign;
    if (isInfinite(a) || isInfinite(b))
        return isInfinite(addend) && (addend & kSign) != sign ? invalid(fpscr) : sign | kInfinity;
    if (isInfinite(addend))
        return addend;
    Number x = unpack(a), y = unpack(b), z = unpack(addend);
    return sum(sign, (uint64_t)x.mantissa * y.mantissa, x.exponent + y.exponent, z.sign, z.mantissa, z.exponent,
               fpscr);
}

uint32_t compare(uint32_t a, uint32_t b, bool quietNanInvalid, uint32_t& fpscr)
{
    a = flushInput(a, fpscr);
    b = flushInput(b, fpscr);
    if (isNan(a) || isNan(b))
    {
        if (quietNanInvalid || isSignalling(a) || isSignalling(b))
            fpscr |= kInvalid;
        return 3;
    }
    auto rank = [](uint32_t v) { return (v & kSign) ? -(int32_t)(v & ~kSign) : (int32_t)v; };
    return rank(a) == rank(b) ? 6 : rank(a) < rank(b) ? 8 : 2;
}

uint32_t toFixed(uint32_t a, int fraction, int bits, bool isSigned, bool towardsZero, uint32_t& fpscr)
{
    a = flushInput(a, fpscr);
    if (isNan(a))
    {
        fpscr |= kInvalid;
        return 0;
    }
    Number x = unpack(a);
    bool negative = a & kSign, inexact = false;
    uint64_t limit = isSigned ? (1ull << (bits - 1)) - !negative : negative ? 0 : (1ull << bits) - 1;
    int shift = -(x.exponent + fraction);
    Wide v = isInfinite(a) || (x.mantissa && shift < -64)
               ? (Wide)1 << 100
               : roundShift(x.mantissa, shift, negative, towardsZero ? 3 : fpscr >> 22 & 3, inexact);
    if (v > limit)
    {
        fpscr |= kInvalid;
        v = limit;
    }
    else if (inexact)
        fpscr |= kInexact;
    return negative ? 0u - (uint32_t)v : (uint32_t)v;
}

uint32_t fromFixed(bool negative, uint32_t magnitude, int fraction, bool nearest, uint32_t& fpscr)
{
    if (!magnitude)
        return 0;
    return pack(negative ? kSign : 0, magnitude, -fraction, fpscr, nearest ? 0 : fpscr >> 22 & 3);
}

uint32_t toHalf(uint32_t a, uint32_t& fpscr)
{
    a = flushInput(a, fpscr);
    uint32_t sign = a >> 16 & 0x8000, mode = fpscr >> 22 & 3;
    bool alternative = fpscr & kAlternativeHalf; // no infinities and NaNs, but a larger range
    if (isNan(a))
    {
        if (isSignalling(a) || alternative)
            fpscr |= kInvalid;
        return alternative ? sign : (fpscr & kDefaultNan) ? 0x7E00 : sign | 0x7E00 | (a >> 13 & 0x1FF);
    }
    if (isInfinite(a))
    {
        if (!alternative)
            return sign | 0x7C00;
        fpscr |= kInvalid;
        return sign | 0x7FFF;
    }
    if (isZero(a))
        return sign;
    Number x = unpack(a);
    int top = x.exponent + topBit(x.mantissa), lowest = std::max(top, -14) - 10;
    bool inexact;
    uint32_t m = (uint32_t)roundShift(x.mantissa, lowest - x.exponent, sign, mode, inexact);
    uint32_t bits = m < 1024 ? m : ((uint32_t)(lowest + 25) << 10) + (m - 1024);
    if (bits >= (alternative ? 0x8000u : 0x7C00u))
    {
        if (alternative)
        {
            fpscr |= kInvalid;
            return sign | 0x7FFF;
        }
        fpscr |= kOverflow | kInexact;
        return sign | (overflowsToInfinity(sign, mode) ? 0x7C00 : 0x7BFF);
    }
    if (inexact)
        fpscr |= kInexact | (top < -14 ? (uint32_t)kUnderflow : 0);
    return sign | bits;
}

uint32_t fromHalf(uint32_t h, uint32_t& fpscr)
{
    uint32_t sign = (h & 0x8000) << 16, e = h >> 10 & 31, m = h & 0x3FF;
    if (e == 31 && !(fpscr & kAlternativeHalf))
    {
        if (!m)
            return sign | kInfinity;
        if (!(m & 0x200))
            fpscr |= kInvalid;
        return (fpscr & kDefaultNan) ? kNan : sign | kNan | m << 13;
    }
    if (!e)
    {
        if (!m)
            return sign;
        int up = 10 - topBit(m); // subnormal there, an ordinary number here
        m = (m << up) & 0x3FF;
        e = 1 - up;
    }
    return sign | (e + 112) << 23 | m << 13;
}
} // namespace fpu
