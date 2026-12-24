// Single precision arithmetic by the rules of the ARM FPU, in integers only.
// The instruction handlers use the FPU of the PC for the everyday cases and
// come here for NaNs, other rounding modes, flush-to-zero and tiny results.
#pragma once
#include <cstdint>

namespace fpu
{
enum Flags : uint32_t // cumulative exception bits of the FPSCR
{
    kInvalid = 1,
    kDivideByZero = 2,
    kOverflow = 4,
    kUnderflow = 8,
    kInexact = 16,
    kInputDenormal = 128
};
enum Mode : uint32_t // control bits of the FPSCR
{
    kAlternativeHalf = 1 << 26,
    kDefaultNan = 1 << 25,
    kFlushToZero = 1 << 24,
    kRounding = 3 << 22,
    // With any of these set the FPU of the PC would give other results.
    kSpecialModes = kDefaultNan | kFlushToZero | kRounding
};

inline bool isNan(uint32_t v) { return (v & 0x7FFFFFFF) > 0x7F800000; }

uint32_t add(uint32_t a, uint32_t b, uint32_t& fpscr);
uint32_t mul(uint32_t a, uint32_t b, uint32_t& fpscr);
uint32_t div(uint32_t a, uint32_t b, uint32_t& fpscr);
uint32_t sqrt(uint32_t a, uint32_t& fpscr);
uint32_t mulAdd(uint32_t addend, uint32_t a, uint32_t b, uint32_t& fpscr); // rounds once
uint32_t compare(uint32_t a, uint32_t b, bool quietNanInvalid, uint32_t& fpscr); // NZCV

// Fixed point numbers with the given count of fraction bits
uint32_t toFixed(uint32_t a, int fraction, int bits, bool isSigned, bool towardsZero, uint32_t& fpscr);
uint32_t fromFixed(bool negative, uint32_t magnitude, int fraction, bool nearest, uint32_t& fpscr);

uint32_t toHalf(uint32_t a, uint32_t& fpscr);
uint32_t fromHalf(uint32_t h, uint32_t& fpscr);
} // namespace fpu
