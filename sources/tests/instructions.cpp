// Instruction tests for the processor core.
//
// Every instruction form is written as assembly text together with a model of
// what the ARMv7-M manual says it does. clang assembles the text, so encoder
// and decoder come from different hands; the models are deliberately naive and
// share no code with the emulator. Floating point is checked against the FPU
// of the PC, wrapped in the ARM rules for NaNs, flushing and flags.
//
//   instructions --emit tests.s        writes the assembly file
//   instructions --run tests.bin       runs it
//   instructions --opcodes ops.bin     writes opcodes for the disassembler
//   instructions --undefined ops.txt   compares with its output
#include "../src/cpu.h"

#include <immintrin.h>

#include <algorithm>
#include <bit>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <string>

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i32 = int32_t;
using i64 = int64_t;

namespace
{
constexpr u32 kSlot = 32;
constexpr u32 kData = 0x20000000, kDataSize = 0x4000, kMiddle = kData + kDataSize / 2;
std::mt19937_64 rng(1234);

//---------------------------------------------------------------- the model

struct Model
{
    u32 r[16];
    bool n, z, c, v, q;
    u32 ge;
    u32 s[32];
    u32 fpscr;
    u32 pc, next; // this instruction and the one after it
    std::vector<u8>* mem;

    u32 load(u32 a, int size)
    {
        u32 value = 0;
        for (int i = 0; i < size; i++)
            value |= (u32)(*mem)[(a + i) - kData] << (8 * i);
        return value;
    }
    void store(u32 a, u32 value, int size)
    {
        for (int i = 0; i < size; i++)
            (*mem)[(a + i) - kData] = (u8)(value >> (8 * i));
    }
    void nz(u32 x)
    {
        n = x >= 0x80000000u;
        z = x == 0;
    }
    u32 addc(u32 x, u32 y, bool carry, bool flags)
    {
        u64 us = (u64)x + y + carry;
        i64 ss = (i64)(i32)x + (i32)y + carry;
        u32 res = (u32)us;
        if (flags)
        {
            nz(res);
            c = res != us;
            v = (i32)res != ss;
        }
        return res;
    }
    u32 logic(u32 x, bool carry, bool flags)
    {
        if (flags)
        {
            nz(x);
            c = carry;
        }
        return x;
    }
    u32 sat(i64 x, i64 lo, i64 hi)
    {
        if (x < lo || x > hi)
            q = true;
        return (u32)(x < lo ? lo : x > hi ? hi : x);
    }
    u32 ssat(i64 x, int bits) { return sat(x, -((i64)1 << (bits - 1)), ((i64)1 << (bits - 1)) - 1); }
    u32 usat(i64 x, int bits) { return sat(x, 0, ((i64)1 << bits) - 1); }
};

// One bit at a time, as slow and simple as it gets
enum { LSL, LSR, ASR, ROR, RRX };
u32 shift(u32 x, int type, u32 amount, bool& carry)
{
    if (type == RRX)
    {
        bool out = x & 1;
        x = x / 2 + (carry ? 0x80000000u : 0);
        carry = out;
        return x;
    }
    for (u32 i = 0; i < amount; i++)
    {
        bool top = x >= 0x80000000u, low = x & 1;
        switch (type)
        {
            case LSL: carry = top, x = x * 2; break;
            case LSR: carry = low, x = x / 2; break;
            case ASR: carry = low, x = x / 2 + (top ? 0x80000000u : 0); break;
            default: carry = low, x = x / 2 + (low ? 0x80000000u : 0); break;
        }
    }
    return x;
}

struct Args
{
    int d = 0, n = 0, m = 0, a = 0;         // core registers
    int sd = 0, sn = 0, sm = 0;             // single precision registers
    std::vector<u32> i;                     // immediates in the order of the text
    bool rotated = false;                   // <c> constant that moves its top bit to C
};

struct Form
{
    std::string text;
    std::function<void(Model&, const Args&)> model;
    int steps = 1;
    bool memory = false, aligned = false, distinct = false;
    int floats = 0;
};
struct Test
{
    const Form* form;
    Args args;
    std::string text;
};
std::vector<Form> forms;
std::vector<Test> tests;

enum Options
{
    kMem = 1,      // %n points to memory, %m is a small index
    kAligned = 2,  // word aligned
    kDistinct = 4, // no register twice
    kFloat = 8
};
void add(const std::string& text, std::function<void(Model&, const Args&)> f, int options = 0, int steps = 1)
{
    Form t;
    t.text = text;
    t.model = std::move(f);
    t.steps = steps;
    t.memory = options & kMem;
    t.aligned = options & kAligned;
    t.distinct = options & (kDistinct | kMem);
    t.floats = options & kFloat;
    forms.push_back(std::move(t));
}

//---------------------------------------------------------------- forms: integer

int sx(u32 x, int bits)
{
    x &= bits == 32 ? ~0u : (1u << bits) - 1;
    return bits < 32 && (x >> (bits - 1)) ? (int)(x - (1u << bits)) : (int)x;
}
using Alu = std::function<u32(Model&, u32 a, u32 b, bool carry, bool flags)>;

void integerForms()
{
    struct Op
    {
        const char* name;
        Alu f;
        int kind; // 0 three operands, 1 move, 2 compare
    };
    static const Op kOps[] = {
        { "and", [](Model& m, u32 a, u32 b, bool c, bool s) { return m.logic(a & b, c, s); }, 0 },
        { "bic", [](Model& m, u32 a, u32 b, bool c, bool s) { return m.logic(a & ~b, c, s); }, 0 },
        { "orr", [](Model& m, u32 a, u32 b, bool c, bool s) { return m.logic(a | b, c, s); }, 0 },
        { "orn", [](Model& m, u32 a, u32 b, bool c, bool s) { return m.logic(a | ~b, c, s); }, 0 },
        { "eor", [](Model& m, u32 a, u32 b, bool c, bool s) { return m.logic(a ^ b, c, s); }, 0 },
        { "add", [](Model& m, u32 a, u32 b, bool, bool s) { return m.addc(a, b, false, s); }, 0 },
        { "adc", [](Model& m, u32 a, u32 b, bool, bool s) { return m.addc(a, b, m.c, s); }, 0 },
        { "sub", [](Model& m, u32 a, u32 b, bool, bool s) { return m.addc(a, ~b, true, s); }, 0 },
        { "sbc", [](Model& m, u32 a, u32 b, bool, bool s) { return m.addc(a, ~b, m.c, s); }, 0 },
        { "rsb", [](Model& m, u32 a, u32 b, bool, bool s) { return m.addc(~a, b, true, s); }, 0 },
        { "mov", [](Model& m, u32, u32 b, bool c, bool s) { return m.logic(b, c, s); }, 1 },
        { "mvn", [](Model& m, u32, u32 b, bool c, bool s) { return m.logic(~b, c, s); }, 1 },
        { "tst", [](Model& m, u32 a, u32 b, bool c, bool) { return m.logic(a & b, c, true); }, 2 },
        { "teq", [](Model& m, u32 a, u32 b, bool c, bool) { return m.logic(a ^ b, c, true); }, 2 },
        { "cmn", [](Model& m, u32 a, u32 b, bool, bool) { return m.addc(a, b, false, true); }, 2 },
        { "cmp", [](Model& m, u32 a, u32 b, bool, bool) { return m.addc(a, ~b, true, true); }, 2 },
    };
    for (const Op& op : kOps)
        for (bool s : { false, true })
        {
            if (op.kind == 2 && !s)
                continue;
            std::string name = std::string(op.name) + (s && op.kind != 2 ? "s" : "") + ".w ";
            std::string plain = name.substr(0, name.size() - 3) + " "; // the assembler picks the size
            std::string regs = op.kind == 0 ? "%d, %n, " : op.kind == 1 ? "%d, " : "%n, ";
            auto store = [=](Model& m, const Args& a, u32 b, bool c) {
                u32 res = op.f(m, m.r[a.n], b, c, s);
                if (op.kind != 2)
                    m.r[a.d] = res;
            };
            add(plain + regs + "#<c>", [=](Model& m, const Args& a) {
                store(m, a, a.i[0], a.rotated ? a.i[0] >> 31 : m.c);
            });
            add(name + regs + "%m", [=](Model& m, const Args& a) { store(m, a, m.r[a.m], m.c); });
            static const char* kTypes[] = { "lsl", "lsr", "asr", "ror" };
            if (op.kind != 1)
                for (int t = 0; t < 4; t++)
                    add(name + regs + "%m, " + kTypes[t] + (t == 0 || t == 3 ? " #<1:31>" : " #<1:32>"),
                        [=](Model& m, const Args& a) {
                            bool c = m.c;
                            u32 b = shift(m.r[a.m], t, a.i[0], c);
                            store(m, a, b, c);
                        });
            if (op.kind != 1)
                add(name + regs + "%m, rrx", [=](Model& m, const Args& a) {
                    bool c = m.c;
                    u32 b = shift(m.r[a.m], RRX, 1, c);
                    store(m, a, b, c);
                });
        }
    // 16-bit forms
    for (int i : { 5, 7 })
    {
        const Op& op = kOps[i];
        std::string name = std::string(op.name) + "s.n ";
        add(name + "%D, %N, #<0:7>",
            [=](Model& m, const Args& a) { m.r[a.d] = op.f(m, m.r[a.n], a.i[0], 0, true); });
        add(name + "%D, #<8:255>", [=](Model& m, const Args& a) { m.r[a.d] = op.f(m, m.r[a.d], a.i[0], 0, true); });
        add(name + "%D, %N, %M", [=](Model& m, const Args& a) { m.r[a.d] = op.f(m, m.r[a.n], m.r[a.m], 0, true); });
    }
    for (int i : { 0, 1, 2, 4, 6, 8, 12, 14, 15 })
    {
        const Op& op = kOps[i];
        std::string name = std::string(op.name) + (op.kind == 0 ? "s" : "") + ".n %D, %M";
        add(name, [=](Model& m, const Args& a) {
            u32 res = op.f(m, m.r[a.d], m.r[a.m], m.c, true);
            if (op.kind == 0)
                m.r[a.d] = res;
        });
    }
    add("mvns.n %D, %M", [](Model& m, const Args& a) { m.r[a.d] = m.logic(~m.r[a.m], m.c, true); });
    add("rsbs.n %D, %N, #0", [](Model& m, const Args& a) { m.r[a.d] = m.addc(~m.r[a.n], 0, true, true); });
    add("muls.n %D, %N, %D", [](Model& m, const Args& a) { m.nz(m.r[a.d] = m.r[a.n] * m.r[a.d]); });
    add("movs.n %D, #<0:255>", [](Model& m, const Args& a) { m.nz(m.r[a.d] = a.i[0]); });
    add("cmp.n %N, #<0:255>", [](Model& m, const Args& a) { m.addc(m.r[a.n], ~a.i[0], true, true); });
    add("movs.n %D, %M", [](Model& m, const Args& a) { m.nz(m.r[a.d] = m.r[a.m]); });
    add("mov.n %d, %m", [](Model& m, const Args& a) { m.r[a.d] = m.r[a.m]; });
    add("mov.n %d, pc", [](Model& m, const Args& a) { m.r[a.d] = m.pc + 4; });
    add("mov.n %d, sp", [](Model& m, const Args& a) { m.r[a.d] = m.r[13]; });
    add("add.n %d, %m", [](Model& m, const Args& a) { m.r[a.d] += m.r[a.m]; });
    add("add.n %d, pc", [](Model& m, const Args& a) { m.r[a.d] += m.pc + 4; });
    add("cmp.n r8, %m", [](Model& m, const Args& a) { m.addc(m.r[8], ~m.r[a.m], true, true); });
    add("cmp.n %n, r11", [](Model& m, const Args& a) { m.addc(m.r[a.n], ~m.r[11], true, true); });
    add("add.n %D, sp, #<0:1020:4>", [](Model& m, const Args& a) { m.r[a.d] = m.r[13] + a.i[0]; });
    add("add.n sp, #<0:508:4>", [](Model& m, const Args& a) { m.r[13] += a.i[0]; });
    add("sub.n sp, #<0:508:4>", [](Model& m, const Args& a) { m.r[13] -= a.i[0]; });
    add("subw sp, sp, #<256:4092:4>", [](Model& m, const Args& a) { m.r[13] -= a.i[0]; });
    add("adr.n %D, .+4+<0:1020:4>", [](Model& m, const Args& a) { m.r[a.d] = ((m.pc + 4) & ~3u) + a.i[0]; });
    add("addw %d, %n, #<0:4095>", [](Model& m, const Args& a) { m.r[a.d] = m.r[a.n] + a.i[0]; });
    add("subw %d, %n, #<0:4095>", [](Model& m, const Args& a) { m.r[a.d] = m.r[a.n] - a.i[0]; });
    add("movw %d, #<0:65535>", [](Model& m, const Args& a) { m.r[a.d] = a.i[0]; });
    add("movt %d, #<0:65535>", [](Model& m, const Args& a) { m.r[a.d] = m.r[a.d] % 65536 + a.i[0] * 65536; });

    static const char* kShifts[] = { "lsl", "lsr", "asr", "ror" };
    for (int t = 0; t < 4; t++)
    {
        auto byReg = [=](Model& m, int d, int n, int rm, bool s) {
            bool c = m.c;
            u32 res = shift(m.r[n], t, m.r[rm] % 256, c);
            m.r[d] = m.logic(res, c, s);
        };
        std::string n = kShifts[t];
        add(n + "s.n %D, %M", [=](Model& m, const Args& a) { byReg(m, a.d, a.d, a.m, true); });
        add(n + "s.w %d, %n, %m", [=](Model& m, const Args& a) { byReg(m, a.d, a.n, a.m, true); });
        add(n + ".w %d, %n, %m", [=](Model& m, const Args& a) { byReg(m, a.d, a.n, a.m, false); });
        std::string range = t == 0 || t == 3 ? "#<1:31>" : "#<1:32>";
        auto byImm = [=](Model& m, const Args& a) {
            bool c = m.c;
            u32 res = shift(m.r[a.m], t, a.i[0], c);
            m.r[a.d] = m.logic(res, c, true);
        };
        if (t != 3)
            add(n + "s.n %D, %M, " + range, byImm);
        add(n + "s.w %d, %m, " + range, byImm);
    }
    add("rrxs %d, %m", [](Model& m, const Args& a) {
        bool c = m.c;
        u32 res = shift(m.r[a.m], RRX, 1, c);
        m.r[a.d] = m.logic(res, c, true);
    });

    // multiply and divide
    add("mul %d, %n, %m", [](Model& m, const Args& a) { m.r[a.d] = m.r[a.n] * m.r[a.m]; });
    add("mla %d, %n, %m, %a", [](Model& m, const Args& a) { m.r[a.d] = m.r[a.a] + m.r[a.n] * m.r[a.m]; });
    add("mls %d, %n, %m, %a", [](Model& m, const Args& a) { m.r[a.d] = m.r[a.a] - m.r[a.n] * m.r[a.m]; });
    add("udiv %d, %n, %m",
        [](Model& m, const Args& a) { m.r[a.d] = m.r[a.m] ? m.r[a.n] / m.r[a.m] : 0; });
    add("sdiv %d, %n, %m", [](Model& m, const Args& a) {
        i64 x = (i32)m.r[a.n], y = (i32)m.r[a.m];
        m.r[a.d] = y ? (u32)(x / y) : 0;
    });
    auto wide = [](const Model& m, const Args& a) { return (u64)m.r[a.a] << 32 | m.r[a.d]; };
    auto put = [](Model& m, const Args& a, u64 x) { m.r[a.d] = (u32)x, m.r[a.a] = (u32)(x >> 32); };
    add("umull %d, %a, %n, %m", [=](Model& m, const Args& a) { put(m, a, (u64)m.r[a.n] * m.r[a.m]); }, kDistinct);
    add("smull %d, %a, %n, %m",
        [=](Model& m, const Args& a) { put(m, a, (u64)((i64)(i32)m.r[a.n] * (i32)m.r[a.m])); }, kDistinct);
    add("umlal %d, %a, %n, %m",
        [=](Model& m, const Args& a) { put(m, a, wide(m, a) + (u64)m.r[a.n] * m.r[a.m]); }, kDistinct);
    add("smlal %d, %a, %n, %m",
        [=](Model& m, const Args& a) { put(m, a, wide(m, a) + (u64)((i64)(i32)m.r[a.n] * (i32)m.r[a.m])); },
        kDistinct);
    add("umaal %d, %a, %n, %m",
        [=](Model& m, const Args& a) { put(m, a, (u64)m.r[a.n] * m.r[a.m] + m.r[a.d] + m.r[a.a]); }, kDistinct);

    // DSP multiplies. Q is set when the final addition overflows.
    auto accumulate = [](Model& m, i64 x) {
        if (x != (i32)x)
            m.q = true;
        return (u32)x;
    };
    for (int x = 0; x < 2; x++)
        for (int y = 0; y < 2; y++)
        {
            std::string suffix = std::string(x ? "t" : "b") + (y ? "t" : "b");
            auto product = [=](Model& m, const Args& a) {
                return (i64)sx(m.r[a.n] >> (16 * x), 16) * sx(m.r[a.m] >> (16 * y), 16);
            };
            add("smul" + suffix + " %d, %n, %m", [=](Model& m, const Args& a) { m.r[a.d] = (u32)product(m, a); });
            add("smla" + suffix + " %d, %n, %m, %a",
                [=](Model& m, const Args& a) { m.r[a.d] = accumulate(m, product(m, a) + (i32)m.r[a.a]); });
            add("smlal" + suffix + " %d, %a, %n, %m",
                [=](Model& m, const Args& a) { put(m, a, wide(m, a) + (u64)product(m, a)); }, kDistinct);
        }
    for (int y = 0; y < 2; y++)
    {
        auto product = [=](Model& m, const Args& a) {
            i64 p = (i64)(i32)m.r[a.n] * sx(m.r[a.m] >> (16 * y), 16);
            return (i64)std::floor((long double)p / 65536);
        };
        std::string t = y ? "t" : "b";
        add("smulw" + t + " %d, %n, %m", [=](Model& m, const Args& a) { m.r[a.d] = (u32)product(m, a); });
        add("smlaw" + t + " %d, %n, %m, %a",
            [=](Model& m, const Args& a) { m.r[a.d] = accumulate(m, product(m, a) + (i32)m.r[a.a]); });
    }
    for (int sub = 0; sub < 2; sub++)
        for (int cross = 0; cross < 2; cross++)
        {
            auto product = [=](Model& m, const Args& a) {
                u32 x = m.r[a.n], y = m.r[a.m];
                i64 lo = (i64)sx(x, 16) * sx(cross ? y >> 16 : y, 16);
                i64 hi = (i64)sx(x >> 16, 16) * sx(cross ? y : y >> 16, 16);
                return sub ? lo - hi : lo + hi;
            };
            std::string n = sub ? "s" : "a", x = cross ? "x" : "";
            add("smu" + n + "d" + x + " %d, %n, %m",
                [=](Model& m, const Args& a) { m.r[a.d] = accumulate(m, product(m, a)); });
            add("sml" + n + "d" + x + " %d, %n, %m, %a",
                [=](Model& m, const Args& a) { m.r[a.d] = accumulate(m, product(m, a) + (i32)m.r[a.a]); });
            add("sml" + n + "ld" + x + " %d, %a, %n, %m",
                [=](Model& m, const Args& a) { put(m, a, wide(m, a) + (u64)product(m, a)); }, kDistinct);
        }
    for (int round = 0; round < 2; round++)
    {
        std::string r = round ? "r" : "";
        u64 half = round ? 0x80000000u : 0;
        auto product = [](Model& m, const Args& a) { return (u64)((i64)(i32)m.r[a.n] * (i32)m.r[a.m]); };
        add("smmul" + r + " %d, %n, %m",
            [=](Model& m, const Args& a) { m.r[a.d] = (u32)((product(m, a) + half) >> 32); });
        add("smmla" + r + " %d, %n, %m, %a", [=](Model& m, const Args& a) {
            m.r[a.d] = (u32)((((u64)m.r[a.a] << 32) + product(m, a) + half) >> 32);
        });
        add("smmls" + r + " %d, %n, %m, %a", [=](Model& m, const Args& a) {
            m.r[a.d] = (u32)((((u64)m.r[a.a] << 32) - product(m, a) + half) >> 32);
        });
    }
    auto sad = [](Model& m, const Args& a) {
        u32 sum = 0;
        for (int i = 0; i < 32; i += 8)
            sum += std::abs((int)(m.r[a.n] >> i & 255) - (int)(m.r[a.m] >> i & 255));
        return sum;
    };
    add("usad8 %d, %n, %m", [=](Model& m, const Args& a) { m.r[a.d] = sad(m, a); });
    add("usada8 %d, %n, %m, %a", [=](Model& m, const Args& a) { m.r[a.d] = sad(m, a) + m.r[a.a]; });

    // saturation
    add("ssat %d, #<1:32>, %n", [](Model& m, const Args& a) { m.r[a.d] = m.ssat((i32)m.r[a.n], a.i[0]); });
    add("usat %d, #<0:31>, %n", [](Model& m, const Args& a) { m.r[a.d] = m.usat((i32)m.r[a.n], a.i[0]); });
    for (int t : { LSL, ASR })
    {
        std::string n = t == LSL ? ", lsl #<1:31>" : ", asr #<1:31>";
        auto operand = [=](Model& m, const Args& a) {
            bool c = false;
            return (i64)(i32)shift(m.r[a.n], t, a.i[1], c);
        };
        add("ssat %d, #<1:32>, %n" + n, [=](Model& m, const Args& a) { m.r[a.d] = m.ssat(operand(m, a), a.i[0]); });
        add("usat %d, #<0:31>, %n" + n, [=](Model& m, const Args& a) { m.r[a.d] = m.usat(operand(m, a), a.i[0]); });
    }
    add("ssat16 %d, #<1:16>, %n", [](Model& m, const Args& a) {
        u32 x = m.r[a.n];
        m.r[a.d] = m.ssat(sx(x, 16), a.i[0]) % 65536 + m.ssat(sx(x >> 16, 16), a.i[0]) * 65536;
    });
    add("usat16 %d, #<0:15>, %n", [](Model& m, const Args& a) {
        u32 x = m.r[a.n];
        m.r[a.d] = m.usat(sx(x, 16), a.i[0]) + m.usat(sx(x >> 16, 16), a.i[0]) * 65536;
    });
    add("qadd %d, %m, %n",
        [](Model& m, const Args& a) { m.r[a.d] = m.ssat((i64)(i32)m.r[a.m] + (i32)m.r[a.n], 32); });
    add("qsub %d, %m, %n",
        [](Model& m, const Args& a) { m.r[a.d] = m.ssat((i64)(i32)m.r[a.m] - (i32)m.r[a.n], 32); });
    add("qdadd %d, %m, %n", [](Model& m, const Args& a) {
        i64 twice = (i32)m.ssat(2 * (i64)(i32)m.r[a.n], 32);
        m.r[a.d] = m.ssat((i32)m.r[a.m] + twice, 32);
    });
    add("qdsub %d, %m, %n", [](Model& m, const Args& a) {
        i64 twice = (i32)m.ssat(2 * (i64)(i32)m.r[a.n], 32);
        m.r[a.d] = m.ssat((i32)m.r[a.m] - twice, 32);
    });

    // parallel arithmetic
    static const char* kPrefix[] = { "s", "q", "sh", "u", "uq", "uh" };
    static const char* kKind[] = { "add8", "sub8", "add16", "sub16", "asx", "sax" };
    for (int p = 0; p < 6; p++)
        for (int k = 0; k < 6; k++)
            add(std::string(kPrefix[p]) + kKind[k] + " %d, %n, %m", [=](Model& m, const Args& a) {
                bool uns = p >= 3;
                int width = k < 2 ? 8 : 16, lanes = 32 / width, mode = p % 3;
                u32 res = 0, ge = 0;
                for (int i = 0; i < lanes; i++)
                {
                    int other = k >= 4 ? 1 - i : i;
                    u32 xr = m.r[a.n] >> (i * width), yr = m.r[a.m] >> (other * width);
                    u32 mask = (1u << width) - 1;
                    int x = uns ? (int)(xr & mask) : sx(xr, width), y = uns ? (int)(yr & mask) : sx(yr, width);
                    bool minus = k == 1 || k == 3 || (k == 4 && i == 0) || (k == 5 && i == 1);
                    int sum = minus ? x - y : x + y, out = sum;
                    if (mode == 1)
                    {
                        int lo = uns ? 0 : -(1 << (width - 1)), hi = uns ? (int)mask : (1 << (width - 1)) - 1;
                        out = std::clamp(sum, lo, hi);
                    }
                    else if (mode == 2)
                        out = (int)std::floor(sum / 2.0);
                    res |= ((u32)out & mask) << (i * width);
                    bool flag = uns && !minus ? sum > (int)mask : sum >= 0;
                    if (flag)
                        ge |= (width == 8 ? 1u : 3u) << (i * (width / 8));
                }
                if (mode == 0)
                    m.ge = ge;
                m.r[a.d] = res;
            });
    add("sel %d, %n, %m", [](Model& m, const Args& a) {
        u32 res = 0;
        for (int i = 0; i < 4; i++)
            res |= m.r[(m.ge >> i & 1) ? a.n : a.m] & (0xFFu << (8 * i));
        m.r[a.d] = res;
    });

    // bit fields and packing
    for (bool sgn : { false, true })
        add(sgn ? "sbfx %d, %n, #<b:w>" : "ubfx %d, %n, #<b:w>", [=](Model& m, const Args& a) {
            u32 res = 0;
            for (u32 i = 0; i < 32; i++)
            {
                u32 from = i < a.i[1] ? i : a.i[1] - 1;
                if (i < a.i[1] || sgn)
                    res |= (m.r[a.n] >> (a.i[0] + from) & 1) << i;
            }
            m.r[a.d] = res;
        });
    for (bool clear : { false, true })
        add(clear ? "bfc %d, #<b:w>" : "bfi %d, %n, #<b:w>", [=](Model& m, const Args& a) {
            u32 src = clear ? 0 : m.r[a.n], res = m.r[a.d];
            for (u32 i = 0; i < a.i[1]; i++)
            {
                res &= ~(1u << (a.i[0] + i));
                res |= (src >> i & 1) << (a.i[0] + i);
            }
            m.r[a.d] = res;
        });
    add("pkhbt %d, %n, %m",
        [](Model& m, const Args& a) { m.r[a.d] = m.r[a.n] % 65536 + (m.r[a.m] >> 16) * 65536; });
    add("pkhbt %d, %n, %m, lsl #<1:31>", [](Model& m, const Args& a) {
        bool c = false;
        m.r[a.d] = m.r[a.n] % 65536 + (shift(m.r[a.m], LSL, a.i[0], c) >> 16) * 65536;
    });
    add("pkhtb %d, %n, %m, asr #<1:32>", [](Model& m, const Args& a) {
        bool c = false;
        m.r[a.d] = (m.r[a.n] >> 16) * 65536 + shift(m.r[a.m], ASR, a.i[0], c) % 65536;
    });
    for (bool uns : { false, true })
        for (int k = 0; k < 3; k++)
            for (int rot = 0; rot < 32; rot += 8)
            {
                static const char* kNames[] = { "b", "h", "b16" };
                auto value = [=](Model& m, const Args& a, u32 base) {
                    bool c = false;
                    u32 x = shift(m.r[a.m], ROR, rot, c);
                    if (k == 2)
                    {
                        u32 lo = uns ? x & 255 : sx(x, 8), hi = uns ? x >> 16 & 255 : sx(x >> 16, 8);
                        return ((base + lo) & 0xFFFF) | ((base >> 16) + hi) << 16;
                    }
                    int w = k ? 16 : 8;
                    return base + (uns ? x & ((1u << w) - 1) : (u32)sx(x, w));
                };
                std::string r = rot ? ", ror #" + std::to_string(rot) : "", u = uns ? "u" : "s";
                add(u + "xt" + kNames[k] + (k == 2 ? " %d, %m" : ".w %d, %m") + r,
                    [=](Model& m, const Args& a) { m.r[a.d] = value(m, a, 0); });
                add(u + "xta" + kNames[k] + " %d, %n, %m" + r,
                    [=](Model& m, const Args& a) { m.r[a.d] = value(m, a, m.r[a.n]); });
                if (!rot && k < 2)
                    add(u + "xt" + kNames[k] + ".n %D, %M",
                        [=](Model& m, const Args& a) { m.r[a.d] = value(m, a, 0); });
            }
    auto bytes = [](u32 x, int a, int b, int c, int d) { // new order, lowest byte first
        auto at = [&](int i) { return x >> (8 * i) & 255; };
        return at(a) | at(b) << 8 | at(c) << 16 | at(d) << 24;
    };
    for (const char* w : { ".n %D, %M", ".w %d, %m" })
    {
        add(std::string("rev") + w, [=](Model& m, const Args& a) { m.r[a.d] = bytes(m.r[a.m], 3, 2, 1, 0); });
        add(std::string("rev16") + w, [=](Model& m, const Args& a) { m.r[a.d] = bytes(m.r[a.m], 1, 0, 3, 2); });
        add(std::string("revsh") + w,
            [=](Model& m, const Args& a) { m.r[a.d] = sx(bytes(m.r[a.m], 1, 0, 1, 0), 16); });
    }
    add("rbit %d, %m", [](Model& m, const Args& a) {
        u32 res = 0;
        for (int i = 0; i < 32; i++)
            res |= (m.r[a.m] >> i & 1) << (31 - i);
        m.r[a.d] = res;
    });
    add("clz %d, %m", [](Model& m, const Args& a) {
        u32 x = m.r[a.m], count = 0;
        while (count < 32 && !(x >> (31 - count) & 1))
            count++;
        m.r[a.d] = count;
    });

    // status register
    add("mrs %d, apsr", [](Model& m, const Args& a) {
        m.r[a.d] = (u32)m.n << 31 | (u32)m.z << 30 | (u32)m.c << 29 | (u32)m.v << 28 | (u32)m.q << 27 | m.ge << 16;
    });
    for (int mask = 1; mask < 4; mask++)
        add(std::string("msr apsr_") + (mask == 1 ? "g" : mask == 2 ? "nzcvq" : "nzcvqg") + ", %n",
            [=](Model& m, const Args& a) {
                u32 x = m.r[a.n];
                if (mask & 2)
                    m.n = x >> 31, m.z = x >> 30 & 1, m.c = x >> 29 & 1, m.v = x >> 28 & 1, m.q = x >> 27 & 1;
                if (mask & 1)
                    m.ge = x >> 16 & 15;
            });
}

//---------------------------------------------------------------- forms: branches and IT

bool holds(const Model& m, int cond)
{
    switch (cond)
    {
        case 0: return m.z;
        case 1: return !m.z;
        case 2: return m.c;
        case 3: return !m.c;
        case 4: return m.n;
        case 5: return !m.n;
        case 6: return m.v;
        case 7: return !m.v;
        case 8: return m.c && !m.z;
        case 9: return !m.c || m.z;
        case 10: return m.n == m.v;
        case 11: return m.n != m.v;
        case 12: return !m.z && m.n == m.v;
        default: return m.z || m.n != m.v;
    }
}
const char* kConditions[] = { "eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le" };

void branchForms()
{
    for (int c = 0; c < 14; c++)
    {
        std::string k = kConditions[c];
        add("b" + k + ".n .+4+<0:254:2>", [=](Model& m, const Args& a) {
            if (holds(m, c))
                m.next = m.pc + 4 + a.i[0];
        });
        add("b" + k + ".n .+4-<2:256:2>", [=](Model& m, const Args& a) {
            if (holds(m, c))
                m.next = m.pc + 4 - a.i[0];
        });
        add("b" + k + ".w .+4+<0:1048574:2>", [=](Model& m, const Args& a) {
            if (holds(m, c))
                m.next = m.pc + 4 + a.i[0];
        });
        add("b" + k + ".w .+4-<2:1048576:2>", [=](Model& m, const Args& a) {
            if (holds(m, c))
                m.next = m.pc + 4 - a.i[0];
        });
        // The first instruction changes the flags the second one was chosen by.
        add("itt " + k + "\n add" + k + ".n %D, %N, %M\n adds" + k + ".w %a, %n, #1",
            [=](Model& m, const Args& a) {
                if (!holds(m, c))
                    return;
                m.r[a.d] = m.r[a.n] + m.r[a.m]; // no flags inside an IT block
                m.r[a.a] = m.addc(m.r[a.n], 1, false, true);
            },
            kDistinct, 3);
        std::string other = kConditions[c ^ 1];
        add("itete " + k + "\n mov" + k + ".n %D, #<0:255>\n lsl" + other + ".n %N, %M, #3\n cmp" + k +
              ".n %M, #7\n mvn" + other + ".n %M, %D",
            [=](Model& m, const Args& a) {
                if (holds(m, c))
                {
                    m.r[a.d] = a.i[0];
                    m.addc(m.r[a.m], ~7u, true, true); // compares do set them
                    if (!holds(m, c))
                        m.r[a.m] = ~m.r[a.d];
                }
                else
                {
                    m.r[a.n] = m.r[a.m] * 8;
                    m.r[a.m] = ~m.r[a.d];
                }
            },
            kDistinct, 5);
    }
    add("b.n .+4+<0:2046:2>", [](Model& m, const Args& a) { m.next = m.pc + 4 + a.i[0]; });
    add("b.n .+4-<2:2048:2>", [](Model& m, const Args& a) { m.next = m.pc + 4 - a.i[0]; });
    add("b.w .+4+<0:16777214:2>", [](Model& m, const Args& a) { m.next = m.pc + 4 + a.i[0]; });
    add("b.w .+4-<2:65536:2>", [](Model& m, const Args& a) { m.next = m.pc + 4 - a.i[0]; });
    add("bl .+4+<0:16777214:2>", [](Model& m, const Args& a) {
        m.r[14] = (m.pc + 4) | 1;
        m.next = m.pc + 4 + a.i[0];
    });
    add("cbz %N, .+4+<0:126:2>", [](Model& m, const Args& a) {
        if (!m.r[a.n])
            m.next = m.pc + 4 + a.i[0];
    });
    add("cbnz %N, .+4+<0:126:2>", [](Model& m, const Args& a) {
        if (m.r[a.n])
            m.next = m.pc + 4 + a.i[0];
    });
    // Targets in registers
    add("movw %n, #<1:65535:2>\n bx %n",
        [](Model& m, const Args& a) { m.r[a.n] = a.i[0], m.next = a.i[0] & ~1u; }, 0, 2);
    add("movw %n, #<1:65535:2>\n blx %n", [](Model& m, const Args& a) {
        m.r[a.n] = a.i[0];
        m.next = a.i[0] & ~1u;
        m.r[14] = (m.pc + 6) | 1;
    }, 0, 2);
    add("movw %n, #<0:65535>\n mov.n pc, %n",
        [](Model& m, const Args& a) { m.r[a.n] = a.i[0], m.next = a.i[0] & ~1u; }, 0, 2);
    add("movw %n, #<0:65534:2>\n add.n pc, %n",
        [](Model& m, const Args& a) { m.r[a.n] = a.i[0], m.next = m.pc + 8 + a.i[0]; }, 0, 2);
    add("tbb [%n, %m]", [](Model& m, const Args& a) { m.next = m.pc + 4 + 2 * m.load(m.r[a.n] + m.r[a.m], 1); }, kMem);
    add("tbh [%n, %m, lsl #1]",
        [](Model& m, const Args& a) { m.next = m.pc + 4 + 2 * m.load(m.r[a.n] + 2 * m.r[a.m], 2); }, kMem);
}

//---------------------------------------------------------------- forms: memory

void memoryForms()
{
    struct Kind
    {
        const char* name;
        int size;
        bool load, sgn;
    };
    static const Kind kKinds[] = { { "ldr", 4, true, false },  { "ldrh", 2, true, false }, { "ldrb", 1, true, false },
                                   { "ldrsh", 2, true, true }, { "ldrsb", 1, true, true }, { "str", 4, false, false },
                                   { "strh", 2, false, false }, { "strb", 1, false, false } };
    for (const Kind& k : kKinds)
    {
        auto access = [=](Model& m, u32 address, int reg) {
            if (!k.load)
                m.store(address, m.r[reg], k.size);
            else
            {
                u32 v = m.load(address, k.size);
                m.r[reg] = k.sgn ? (u32)sx(v, k.size * 8) : v;
            }
        };
        std::string n = k.name, size = std::to_string(k.size);
        if (!k.sgn)
            add(n + ".n %D, [%N, #<0:" + std::to_string(31 * k.size) + ":" + size + ">]",
                [=](Model& m, const Args& a) { access(m, m.r[a.n] + a.i[0], a.d); }, kMem);
        add(n + ".n %D, [%N, %M]", [=](Model& m, const Args& a) { access(m, m.r[a.n] + m.r[a.m], a.d); }, kMem);
        add(n + ".w %d, [%n, #<0:4095>]", [=](Model& m, const Args& a) { access(m, m.r[a.n] + a.i[0], a.d); }, kMem);
        add(n + " %d, [%n, #-<1:255>]", [=](Model& m, const Args& a) { access(m, m.r[a.n] - a.i[0], a.d); }, kMem);
        for (int s = 0; s < 4; s++)
            add(n + ".w %d, [%n, %m, lsl #" + std::to_string(s) + "]",
                [=](Model& m, const Args& a) { access(m, m.r[a.n] + m.r[a.m] * (1 << s), a.d); }, kMem);
        for (int sign : { 1, -1 })
        {
            std::string v = sign > 0 ? "<0:255>" : "-<1:255>";
            add(n + " %d, [%n, #" + v + "]!", [=](Model& m, const Args& a) {
                access(m, m.r[a.n] + sign * a.i[0], a.d);
                m.r[a.n] += sign * a.i[0];
            }, kMem);
            add(n + " %d, [%n], #" + v, [=](Model& m, const Args& a) {
                access(m, m.r[a.n], a.d);
                m.r[a.n] += sign * a.i[0];
            }, kMem);
        }
        add(n + "t %d, [%n, #<0:255>]", [=](Model& m, const Args& a) { access(m, m.r[a.n] + a.i[0], a.d); }, kMem);
    }
    add("ldr.n %D, [sp, #<0:1020:4>]", [](Model& m, const Args& a) { m.r[a.d] = m.load(m.r[13] + a.i[0], 4); });
    add("str.n %D, [sp, #<0:1020:4>]", [](Model& m, const Args& a) { m.store(m.r[13] + a.i[0], m.r[a.d], 4); });
    // Literals: the data is part of the slot
    add("ldr.n %D, 1f\n nop\n .balign 4\n1: .word <0:65535>", [](Model& m, const Args& a) {
        m.r[a.d] = a.i[0];
    });
    add("ldr.w %d, 1f\n nop.w\n1: .word <0:65535>", [](Model& m, const Args& a) { m.r[a.d] = a.i[0]; });
    add("ldrsb.w %d, 1f\n nop.w\n1: .word <0:65535>", [](Model& m, const Args& a) { m.r[a.d] = sx(a.i[0], 8); });
    add("b.n 2f\n .balign 4\n1: .word <0:65535>\n2: ldrh.w %d, 1b", [](Model& m, const Args& a) {
        m.r[a.d] = a.i[0];
        m.next = m.pc + 12;
    }, 0, 2);

    for (int sign : { 1, -1 })
    {
        std::string v = sign > 0 ? "<0:1020:4>" : "-<4:1020:4>";
        for (int mode = 0; mode < 3; mode++)
        {
            std::string at = mode == 0 ? "[%n, #" + v + "]" : mode == 1 ? "[%n, #" + v + "]!" : "[%n], #" + v;
            for (bool load : { true, false })
                add((load ? "ldrd" : "strd") + std::string(" %d, %a, ") + at, [=](Model& m, const Args& a) {
                    u32 moved = m.r[a.n] + sign * a.i[0], address = mode == 2 ? m.r[a.n] : moved;
                    if (load)
                        m.r[a.d] = m.load(address, 4), m.r[a.a] = m.load(address + 4, 4);
                    else
                        m.store(address, m.r[a.d], 4), m.store(address + 4, m.r[a.a], 4);
                    if (mode)
                        m.r[a.n] = moved;
                }, kMem | kAligned);
        }
    }
    struct List
    {
        const char* text;
        std::vector<int> regs;
        bool small;
    };
    static const List kLists[] = { { "{r0, r3, r5}", { 0, 3, 5 }, true },
                                   { "{r1}", { 1 }, true },
                                   { "{r0-r3, r7}", { 0, 1, 2, 3, 7 }, true },
                                   { "{r0, r1, r8, r12, lr}", { 0, 1, 8, 12, 14 }, false },
                                   { "{r2-r11}", { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 }, false } };
    for (const List& l : kLists)
        for (int base = 0; base < 13; base++)
        {
            bool inside = std::count(l.regs.begin(), l.regs.end(), base);
            std::string b = "r" + std::to_string(base);
            int size = (int)l.regs.size() * 4;
            auto move = [=](Model& m, bool load, bool down, bool back) {
                u32 a = down ? m.r[base] - size : m.r[base], end = down ? a : a + size;
                for (int r : l.regs)
                {
                    if (load)
                        m.r[r] = m.load(a, 4);
                    else
                        m.store(a, m.r[r], 4);
                    a += 4;
                }
                if (back && !(load && inside))
                    m.r[base] = end;
            };
            std::string set = "mov.w " + b + ", %n\n ";
            auto prepare = [=](Model& m, const Args& a) { m.r[base] = m.r[a.n]; };
            if (l.small && base < 8 && (!inside || l.regs[0] == base))
                add(set + "stm.n " + b + "!, " + l.text, [=](Model& m, const Args& a) {
                    prepare(m, a);
                    move(m, false, false, true);
                }, kMem | kAligned, 2);
            if (l.small && base < 8)
                add(set + "ldm.n " + b + (inside ? ", " : "!, ") + l.text, [=](Model& m, const Args& a) {
                    prepare(m, a);
                    move(m, true, false, true);
                }, kMem | kAligned, 2);
            if (l.regs.size() < 2)
                continue;
            for (bool back : { false, true })
            {
                if (back && inside)
                    continue;
                for (bool down : { false, true })
                    for (bool load : { false, true })
                        add(set + (load ? "ldm" : "stm") + (down ? "db" : "ia") + ".w " + b + (back ? "!, " : ", ") +
                              l.text,
                            [=](Model& m, const Args& a) {
                                prepare(m, a);
                                move(m, load, down, back);
                            },
                            kMem | kAligned, 2);
            }
        }
    add("push {r0, r4, r7, lr}", [](Model& m, const Args&) {
        m.r[13] -= 16;
        int i = 0;
        for (int r : { 0, 4, 7, 14 })
            m.store(m.r[13] + 4 * i++, m.r[r], 4);
    });
    add("push {r4-r11, lr}", [](Model& m, const Args&) {
        m.r[13] -= 36;
        int i = 0;
        for (int r : { 4, 5, 6, 7, 8, 9, 10, 11, 14 })
            m.store(m.r[13] + 4 * i++, m.r[r], 4);
    });
    add("pop {r1, r2, r6}", [](Model& m, const Args&) {
        int i = 0;
        for (int r : { 1, 2, 6 })
            m.r[r] = m.load(m.r[13] + 4 * i++, 4);
        m.r[13] += 12;
    });
    add("movw lr, #<1:65535:2>\n push {r3, lr}\n pop {r5, pc}", [](Model& m, const Args& a) {
        m.r[14] = a.i[0];
        m.store(m.r[13] - 8, m.r[3], 4);
        m.store(m.r[13] - 4, a.i[0], 4);
        m.r[5] = m.r[3];
        m.next = a.i[0] & ~1u;
    }, 0, 3);
    add("movw lr, #<1:65535:2>\n str lr, [sp, #-4]!\n ldr pc, [sp], #4", [](Model& m, const Args& a) {
        m.r[14] = a.i[0];
        m.store(m.r[13] - 4, a.i[0], 4);
        m.next = a.i[0] & ~1u;
    }, 0, 3);

    // exclusive access
    add("strex %d, %a, [%n]", [](Model& m, const Args& a) { m.r[a.d] = 1; }, kMem | kAligned);
    add("ldrex %m, [%n, #<0:1020:4>]", [](Model& m, const Args& a) { m.r[a.m] = m.load(m.r[a.n] + a.i[0], 4); },
        kMem | kAligned);
    add("ldrex %m, [%n]\n strex %d, %a, [%n]", [](Model& m, const Args& a) {
        m.r[a.m] = m.load(m.r[a.n], 4);
        m.store(m.r[a.n], m.r[a.a], 4);
        m.r[a.d] = 0;
    }, kMem | kAligned, 2);
    add("ldrexb %m, [%n]\n strexb %d, %a, [%n]", [](Model& m, const Args& a) {
        m.r[a.m] = m.load(m.r[a.n], 1);
        m.store(m.r[a.n], m.r[a.a], 1);
        m.r[a.d] = 0;
    }, kMem | kAligned, 2);
    add("ldrexh %m, [%n]\n strexh %d, %a, [%n]", [](Model& m, const Args& a) {
        m.r[a.m] = m.load(m.r[a.n], 2);
        m.store(m.r[a.n], m.r[a.a], 2);
        m.r[a.d] = 0;
    }, kMem | kAligned, 2);
    add("ldrex %m, [%n]\n clrex\n strex %d, %a, [%n]", [](Model& m, const Args& a) {
        m.r[a.m] = m.load(m.r[a.n], 4);
        m.r[a.d] = 1;
    }, kMem | kAligned, 3);
}

//---------------------------------------------------------------- forms: floating point

enum
{
    IOC = 1,
    DZC = 2,
    OFC = 4,
    UFC = 8,
    IXC = 16,
    IDC = 128,
    kAhp = 1 << 26,
    kDn = 1 << 25,
    kFz = 1 << 24
};
constexpr u32 kDefaultNan = 0x7FC00000;
bool nan(u32 x) { return (x & 0x7FFFFFFF) > 0x7F800000; }
bool signalling(u32 x) { return nan(x) && !(x & 0x400000); }
float f(u32 x) { return std::bit_cast<float>(x); }
u32 w(float x) { return std::bit_cast<u32>(x); }

// Subnormal inputs count as zero in flush mode.
u32 input(Model& m, u32 x)
{
    if ((m.fpscr & kFz) && !(x & 0x7F800000) && (x & 0x7FFFFF))
    {
        m.fpscr |= IDC;
        return x & 0x80000000;
    }
    return x;
}
// The first signalling NaN wins, then the first quiet one.
bool nans(Model& m, std::initializer_list<u32> ops, u32& out)
{
    u32 found = 0;
    for (u32 x : ops)
        if (signalling(x) && !found)
            found = x;
    if (found)
        m.fpscr |= IOC;
    for (u32 x : ops)
        if (nan(x) && !found)
            found = x;
    if (!found)
        return false;
    out = (m.fpscr & kDn) ? kDefaultNan : found | 0x400000;
    return true;
}
// Runs one operation on the FPU of the PC with the rounding mode of the guest.
template<typename F>
__attribute__((noinline)) u32 host(Model& m, bool tiny, F op)
{
    static const u32 kMode[] = { 0, 2, 1, 3 }; // nearest, up, down, zero
    u32 saved = _mm_getcsr();
    _mm_setcsr(0x1F80 | kMode[m.fpscr >> 22 & 3] << 13);
    volatile float value = op(); // volatile: has to happen before the flags are read
    u32 res = w(value);
    u32 flags = _mm_getcsr() & 0x3F;
    _mm_setcsr(saved);
    if (tiny && (m.fpscr & kFz))
    {
        m.fpscr |= UFC;
        return res & 0x80000000;
    }
    m.fpscr |= (flags & 1) | (flags & 4 ? DZC : 0) | (flags & 8 ? OFC : 0) | (flags & 32 ? IXC : 0);
    if (tiny && (flags & 32)) // ARM looks at the value before rounding
        m.fpscr |= UFC;
    return nan(res) ? kDefaultNan : res;
}
const double kTiny = 0x1p-126;

u32 fpAdd(Model& m, u32 a, u32 b, bool subtract = false)
{
    a = input(m, a), b = input(m, b);
    u32 res;
    if (nans(m, { a, b }, res))
        return res;
    volatile float x = f(a), y = f(subtract ? b ^ 0x80000000 : b);
    double sum = std::fabs((double)x + (double)y); // exact when it is tiny
    return host(m, sum < kTiny && sum > 0, [&] { return x + y; });
}
u32 fpMul(Model& m, u32 a, u32 b)
{
    a = input(m, a), b = input(m, b);
    u32 res;
    if (nans(m, { a, b }, res))
        return res;
    volatile float x = f(a), y = f(b);
    double p = std::fabs((double)x * (double)y);
    return host(m, p < kTiny && p > 0, [&] { return x * y; });
}
u32 fpDiv(Model& m, u32 a, u32 b)
{
    a = input(m, a), b = input(m, b);
    u32 res;
    if (nans(m, { a, b }, res))
        return res;
    volatile float x = f(a), y = f(b);
    double ax = std::fabs((double)x), ay = std::fabs((double)y);
    return host(m, ax > 0 && std::isfinite(ay) && ax < ay * kTiny, [&] { return x / y; });
}
u32 fpSqrt(Model& m, u32 a)
{
    a = input(m, a);
    u32 res;
    if (nans(m, { a }, res))
        return res;
    volatile float x = f(a);
    return host(m, false, [&] { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x))); });
}
__attribute__((target("fma"), noinline)) float hostFma(float a, float b, float c)
{
    return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(c)));
}
u32 fpFma(Model& m, u32 addend, u32 a, u32 b)
{
    addend = input(m, addend), a = input(m, a), b = input(m, b);
    u32 res;
    bool invalid = (f(a) == 0 && std::isinf(f(b))) || (f(b) == 0 && std::isinf(f(a)));
    bool any = nans(m, { addend, a, b }, res);
    if (invalid && nan(addend) && !signalling(addend))
    {
        m.fpscr |= IOC;
        return kDefaultNan;
    }
    if (any)
        return res;
    double p = (double)f(a) * (double)f(b), c = f(addend);
    bool tiny = p < kTiny - c && p > -kTiny - c && p != -c;
    return host(m, tiny, [&] { return hostFma(f(a), f(b), f(addend)); });
}
// Rounds to an integer in the given mode, exactly.
double toIntegral(double x, int mode)
{
    static const int kRound[] = { FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO };
    if (std::fabs(x) >= 0x1p52)
        return x;
    double down = std::floor(x), rest = x - down;
    switch (kRound[mode])
    {
        case FE_UPWARD: return rest > 0 ? down + 1 : down;
        case FE_DOWNWARD: return down;
        case FE_TOWARDZERO: return x < 0 && rest > 0 ? down + 1 : down;
        default: return rest > 0.5 || (rest == 0.5 && std::fmod(down, 2) != 0) ? down + 1 : down;
    }
}
u32 fpToFixed(Model& m, u32 a, int fraction, int bits, bool sgn, bool towardsZero)
{
    a = input(m, a);
    if (nan(a))
    {
        m.fpscr |= IOC;
        return 0;
    }
    double x = (double)f(a) * std::pow(2.0, fraction);
    double whole = toIntegral(x, towardsZero ? 3 : m.fpscr >> 22 & 3);
    double lo = sgn ? -std::pow(2.0, bits - 1) : 0, hi = std::pow(2.0, sgn ? bits - 1 : bits) - 1;
    if (whole < lo || whole > hi)
    {
        m.fpscr |= IOC;
        whole = whole < lo ? lo : hi;
    }
    else if (whole != x)
        m.fpscr |= IXC;
    return (u32)(i64)whole;
}
u32 fpFromFixed(Model& m, double x, bool nearest)
{
    volatile double d = x;
    u32 keep = m.fpscr & 0xC00000;
    if (nearest)
        m.fpscr &= ~0xC00000u;
    u32 res = host(m, false, [&] { return (float)d; });
    m.fpscr |= keep;
    return res;
}
u32 fpToHalf(Model& m, u32 a)
{
    a = input(m, a);
    u32 sign = a >> 16 & 0x8000;
    bool alternative = m.fpscr & kAhp;
    if (nan(a))
    {
        if (signalling(a) || alternative)
            m.fpscr |= IOC;
        return alternative ? sign : (m.fpscr & kDn) ? 0x7E00 : sign | 0x7E00 | (a >> 13 & 0x1FF);
    }
    double x = std::fabs((double)f(a));
    if (x == 0)
        return sign;
    if (std::isinf(x))
    {
        if (alternative)
            m.fpscr |= IOC;
        return sign | (alternative ? 0x7FFF : 0x7C00);
    }
    int e = std::max(std::ilogb(x), -14);
    double unit = std::pow(2.0, e - 10);
    int mode = m.fpscr >> 22 & 3;
    if (sign && (mode == 1 || mode == 2)) // rounding the magnitude
        mode = 3 - mode;
    double q = toIntegral(x / unit, mode);
    bool inexact = q != x / unit, tiny = x < 0x1p-14;
    u32 bits = (u32)((e + 14) * 1024 + q); // a carry runs into the exponent
    if (bits >= (alternative ? 0x8000u : 0x7C00u))
    {
        if (alternative)
        {
            m.fpscr |= IOC;
            return sign | 0x7FFF;
        }
        m.fpscr |= OFC | IXC;
        return sign | (mode == 0 || mode == 1 ? 0x7C00 : 0x7BFF);
    }
    if (inexact)
        m.fpscr |= IXC | (tiny ? UFC : 0);
    return sign | bits;
}
u32 fpFromHalf(Model& m, u32 h)
{
    u32 sign = (h & 0x8000) << 16, e = h >> 10 & 31, frac = h & 1023;
    if (e == 31 && !(m.fpscr & kAhp))
    {
        if (!frac)
            return sign | 0x7F800000;
        if (!(frac & 512))
            m.fpscr |= IOC;
        return (m.fpscr & kDn) ? kDefaultNan : sign | 0x7FC00000 | frac << 13;
    }
    double x = e ? (1024 + frac) * std::pow(2.0, (int)e - 25) : frac * std::pow(2.0, -24);
    return sign | w((float)x);
}

void floatForms()
{
    auto neg = [](u32 x) { return x ^ 0x80000000; };
    add("vadd.f32 &d, &n, &m", [](Model& m, const Args& a) { m.s[a.sd] = fpAdd(m, m.s[a.sn], m.s[a.sm]); }, kFloat);
    add("vsub.f32 &d, &n, &m", [](Model& m, const Args& a) { m.s[a.sd] = fpAdd(m, m.s[a.sn], m.s[a.sm], true); },
        kFloat);
    add("vmul.f32 &d, &n, &m", [](Model& m, const Args& a) { m.s[a.sd] = fpMul(m, m.s[a.sn], m.s[a.sm]); }, kFloat);
    add("vnmul.f32 &d, &n, &m", [=](Model& m, const Args& a) { m.s[a.sd] = neg(fpMul(m, m.s[a.sn], m.s[a.sm])); },
        kFloat);
    add("vdiv.f32 &d, &n, &m", [](Model& m, const Args& a) { m.s[a.sd] = fpDiv(m, m.s[a.sn], m.s[a.sm]); }, kFloat);
    add("vsqrt.f32 &d, &m", [](Model& m, const Args& a) { m.s[a.sd] = fpSqrt(m, m.s[a.sm]); }, kFloat);
    add("vabs.f32 &d, &m", [](Model& m, const Args& a) { m.s[a.sd] = m.s[a.sm] & 0x7FFFFFFF; }, kFloat);
    add("vneg.f32 &d, &m", [=](Model& m, const Args& a) { m.s[a.sd] = neg(m.s[a.sm]); }, kFloat);
    add("vmov.f32 &d, &m", [](Model& m, const Args& a) { m.s[a.sd] = m.s[a.sm]; }, kFloat);
    for (int v = 0; v < 4; v++)
    {
        static const char* kNames[] = { "vmla", "vmls", "vnmls", "vnmla" };
        static const char* kFused[] = { "vfma", "vfms", "vfnms", "vfnma" };
        bool negAdd = v >= 2, negProduct = v == 1 || v == 3;
        add(std::string(kNames[v]) + ".f32 &d, &n, &m", [=](Model& m, const Args& a) {
            u32 p = fpMul(m, m.s[a.sn], m.s[a.sm]), d = m.s[a.sd];
            m.s[a.sd] = fpAdd(m, negAdd ? neg(d) : d, negProduct ? neg(p) : p);
        }, kFloat);
        add(std::string(kFused[v]) + ".f32 &d, &n, &m", [=](Model& m, const Args& a) {
            u32 n = m.s[a.sn], d = m.s[a.sd];
            m.s[a.sd] = fpFma(m, negAdd ? neg(d) : d, negProduct ? neg(n) : n, m.s[a.sm]);
        }, kFloat);
    }
    for (bool e : { false, true })
        for (bool zero : { false, true })
        {
            auto compare = [=](Model& m, const Args& a) {
                u32 x = input(m, m.s[a.sd]), y = zero ? 0 : input(m, m.s[a.sm]);
                u32 nzcv;
                if (nan(x) || nan(y))
                {
                    nzcv = 3;
                    if (e || signalling(x) || signalling(y))
                        m.fpscr |= IOC;
                }
                else
                    nzcv = f(x) == f(y) ? 6 : f(x) < f(y) ? 8 : 2;
                m.fpscr = (m.fpscr & 0x0FFFFFFF) | nzcv << 28;
            };
            std::string n = std::string(e ? "vcmpe" : "vcmp") + ".f32 &d, " + (zero ? "#0.0" : "&m");
            add(n, compare, kFloat);
            if (!e)
                add(n + "\n vmrs APSR_nzcv, fpscr", [=](Model& m, const Args& a) {
                    compare(m, a);
                    m.n = m.fpscr >> 31, m.z = m.fpscr >> 30 & 1, m.c = m.fpscr >> 29 & 1, m.v = m.fpscr >> 28 & 1;
                }, kFloat, 2);
        }
    for (bool sgn : { false, true })
    {
        std::string t = sgn ? "s32" : "u32";
        auto value = [=](u32 x) { return sgn ? (double)(i32)x : (double)x; };
        add("vcvt." + t + ".f32 &d, &m",
            [=](Model& m, const Args& a) { m.s[a.sd] = fpToFixed(m, m.s[a.sm], 0, 32, sgn, true); }, kFloat);
        add("vcvtr." + t + ".f32 &d, &m",
            [=](Model& m, const Args& a) { m.s[a.sd] = fpToFixed(m, m.s[a.sm], 0, 32, sgn, false); }, kFloat);
        add("vcvt.f32." + t + " &d, &m",
            [=](Model& m, const Args& a) { m.s[a.sd] = fpFromFixed(m, value(m.s[a.sm]), false); }, kFloat);
        add("vcvt." + t + ".f32 &d, &d, #<1:32>",
            [=](Model& m, const Args& a) { m.s[a.sd] = fpToFixed(m, m.s[a.sd], a.i[0], 32, sgn, true); }, kFloat);
        add("vcvt.f32." + t + " &d, &d, #<1:32>", [=](Model& m, const Args& a) {
            m.s[a.sd] = fpFromFixed(m, value(m.s[a.sd]) / std::pow(2.0, a.i[0]), true);
        }, kFloat);
        std::string h = sgn ? "s16" : "u16";
        add("vcvt." + h + ".f32 &d, &d, #<1:16>",
            [=](Model& m, const Args& a) { m.s[a.sd] = fpToFixed(m, m.s[a.sd], a.i[0], 16, sgn, true); }, kFloat);
        add("vcvt.f32." + h + " &d, &d, #<1:16>", [=](Model& m, const Args& a) {
            double x = sgn ? sx(m.s[a.sd], 16) : (int)(m.s[a.sd] & 0xFFFF);
            m.s[a.sd] = fpFromFixed(m, x / std::pow(2.0, a.i[0]), true);
        }, kFloat);
    }
    for (int top = 0; top < 2; top++)
    {
        std::string t = top ? "vcvtt" : "vcvtb";
        add(t + ".f16.f32 &d, &m", [=](Model& m, const Args& a) {
            u32 h = fpToHalf(m, m.s[a.sm]);
            m.s[a.sd] = top ? (m.s[a.sd] & 0xFFFF) | h << 16 : (m.s[a.sd] & 0xFFFF0000) | h;
        }, kFloat);
        add(t + ".f32.f16 &d, &m",
            [=](Model& m, const Args& a) { m.s[a.sd] = fpFromHalf(m, m.s[a.sm] >> (16 * top) & 0xFFFF); }, kFloat);
    }
    static const float kConstants[] = { 1.0f, -2.0f, 0.5f, 31.0f, -0.125f, 1.9375f, 3.5f };
    for (float x : kConstants)
    {
        char text[60];
        snprintf(text, sizeof(text), "vmov.f32 &d, #%.4f", x);
        add(text, [=](Model& m, const Args& a) { m.s[a.sd] = w(x); }, kFloat);
    }
    add("vmov %d, &n", [](Model& m, const Args& a) { m.r[a.d] = m.s[a.sn]; }, kFloat);
    add("vmov &n, %d", [](Model& m, const Args& a) { m.s[a.sn] = m.r[a.d]; }, kFloat);
    add("vmov %d, %a, d7", [](Model& m, const Args& a) { m.r[a.d] = m.s[14], m.r[a.a] = m.s[15]; },
        kFloat | kDistinct);
    add("vmov d7, %d, %a", [](Model& m, const Args& a) { m.s[14] = m.r[a.d], m.s[15] = m.r[a.a]; }, kFloat);
    add("vmov %d, %a, s5, s6", [](Model& m, const Args& a) { m.r[a.d] = m.s[5], m.r[a.a] = m.s[6]; },
        kFloat | kDistinct);
    add("vmov s5, s6, %d, %a", [](Model& m, const Args& a) { m.s[5] = m.r[a.d], m.s[6] = m.r[a.a]; }, kFloat);
    add("vmov.32 d3[1], %d", [](Model& m, const Args& a) { m.s[7] = m.r[a.d]; }, kFloat);
    add("vmrs %d, fpscr", [](Model& m, const Args& a) { m.r[a.d] = m.fpscr; }, kFloat);
    add("vmsr fpscr, %d", [](Model& m, const Args& a) { m.fpscr = m.r[a.d] & 0xF7C0009F; }, kFloat);

    for (int sign : { 1, -1 })
    {
        std::string v = sign > 0 ? "<0:1020:4>" : "-<4:1020:4>";
        add("vldr &d, [%n, #" + v + "]",
            [=](Model& m, const Args& a) { m.s[a.sd] = m.load(m.r[a.n] + sign * a.i[0], 4); }, kFloat | kMem | kAligned);
        add("vstr &d, [%n, #" + v + "]",
            [=](Model& m, const Args& a) { m.store(m.r[a.n] + sign * a.i[0], m.s[a.sd], 4); },
            kFloat | kMem | kAligned);
        add("vldr d9, [%n, #" + v + "]", [=](Model& m, const Args& a) {
            m.s[18] = m.load(m.r[a.n] + sign * a.i[0], 4);
            m.s[19] = m.load(m.r[a.n] + sign * a.i[0] + 4, 4);
        }, kFloat | kMem | kAligned);
    }
    for (bool load : { false, true })
        for (int form = 0; form < 3; form++)
            for (bool dbl : { false, true })
            {
                int first = dbl ? 4 : 5, count = dbl ? 6 : 9;
                std::string list = dbl ? "{d2-d4}" : "{s5-s13}";
                std::string n = std::string(load ? "vldm" : "vstm") + (form == 2 ? "db" : "ia") + " %n" +
                                (form ? "!, " : ", ") + list;
                add(n, [=](Model& m, const Args& a) {
                    u32 address = form == 2 ? m.r[a.n] - count * 4 : m.r[a.n];
                    for (int i = 0; i < count; i++)
                    {
                        if (load)
                            m.s[first + i] = m.load(address + 4 * i, 4);
                        else
                            m.store(address + 4 * i, m.s[first + i], 4);
                    }
                    if (form)
                        m.r[a.n] = form == 2 ? address : address + count * 4;
                }, kFloat | kMem | kAligned);
            }
}

//---------------------------------------------------------------- filling in the text

u32 pick(u32 lo, u32 hi, u32 step = 1) { return lo + (u32)(rng() % ((hi - lo) / step + 1)) * step; }

Test instantiate(const Form& form)
{
    Test t{ &form, {}, {} };
    Args& a = t.args;
    const std::string& s = form.text;
    auto has = [&](const char* x) { return s.find(x) != std::string::npos; };
    auto choose = [&](const char* low) {
        int r = has(low) ? (int)(rng() % 8) : (int)(rng() % 14);
        return r == 13 ? 14 : r;
    };
    do
    {
        a.d = choose("%D"), a.n = choose("%N"), a.m = choose("%M"), a.a = choose("%A");
    } while (form.distinct && (a.d == a.n || a.d == a.m || a.d == a.a || a.n == a.m || a.n == a.a || a.m == a.a));
    if (has("cmp.n %n, r11"))
        a.n = (int)(rng() % 13);
    a.sd = rng() % 32, a.sn = rng() % 32, a.sm = rng() % 32;
    for (size_t i = 0; i < s.size(); i++)
    {
        auto reg = [](int r) { return "r" + std::to_string(r); };
        if (s[i] == '%')
        {
            char c = (char)(s[++i] | 32);
            t.text += reg(c == 'd' ? a.d : c == 'n' ? a.n : c == 'm' ? a.m : a.a);
        }
        else if (s[i] == '&')
        {
            char c = s[++i];
            t.text += "s" + std::to_string(c == 'd' ? a.sd : c == 'n' ? a.sn : a.sm);
        }
        else if (s[i] == '<')
        {
            size_t end = s.find('>', i);
            std::string range = s.substr(i + 1, end - i - 1);
            i = end;
            if (range == "c") // constants of the modified immediate form
            {
                u32 b = pick(1, 255), v;
                switch (rng() % 6)
                {
                    case 0: v = b; break;
                    case 1: v = b * 0x00010001; break;
                    case 2: v = b * 0x01000100; break;
                    case 3: v = b * 0x01010101; break;
                    default:
                        v = std::rotr(b | 0x80, (int)pick(8, 31));
                        a.rotated = true;
                        break;
                }
                a.i.push_back(v);
                t.text += std::to_string(v);
            }
            else if (range == "b:w") // bit field: position and width
            {
                u32 lsb = pick(0, 31), width = pick(1, 32 - lsb);
                a.i.push_back(lsb);
                a.i.push_back(width);
                t.text += std::to_string(lsb) + ", #" + std::to_string(width);
            }
            else
            {
                u32 lo, hi, step = 1;
                sscanf(range.c_str(), "%u:%u:%u", &lo, &hi, &step);
                u32 v = pick(lo, hi, step);
                if (rng() % 8 == 0)
                    v = rng() % 2 ? lo : lo + (hi - lo) / step * step;
                a.i.push_back(v);
                t.text += std::to_string(v);
            }
        }
        else
            t.text += s[i];
    }
    // Branches want a plain symbol as their target.
    if (size_t at = t.text.find(" .+4"); at != std::string::npos && t.text[0] != 'a')
    {
        static int labels = 0;
        std::string label = "target" + std::to_string(labels++);
        t.text = ".set " + label + ", " + t.text.substr(at + 1) + "\n " + t.text.substr(0, at + 1) + label;
    }
    return t;
}
void makeTests(int variants)
{
    integerForms();
    branchForms();
    memoryForms();
    floatForms();
    for (const Form& form : forms)
        for (int i = 0; i < variants; i++)
            tests.push_back(instantiate(form));
}

//---------------------------------------------------------------- running

struct NoIo : IoBus
{
    u32 ioRead(u32, int) override { return 0; }
    void ioWrite(u32, u32, int) override {}
    void runEvents() override {}
    void systemReset() override {}
};
u32 randomWord()
{
    static const u32 kSpecial[] = { 0,      1,       2,          0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x80000001, 0xFFFFFFFE,
                                    0x7FFF, 0x8000,  0xFFFF,     0x10000,    0x7FFF7FFF, 0x80008000, 0xFFFF8000, 0x7F7F7F7F,
                                    0x80808080, 31,  32,         33,         255,        0x00FF00FF };
    u64 x = rng();
    switch (x >> 61)
    {
        case 0:
        case 1: return kSpecial[(x & 0xFFFF) % std::size(kSpecial)];
        case 2: return (u32)x & 0xFF;
        case 3: return (u32)(i32)(int16_t)x;
        default: return (u32)x;
    }
}
u32 randomFloat()
{
    static const u32 kSpecial[] = {
        0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000, 0x7F800001,
        0xFFA12345, 0x7FC12345, 0x00000001, 0x80000001, 0x007FFFFF, 0x00800000, 0x80800000, 0x00800001, 0x7F7FFFFF,
        0xFF7FFFFF, 0x3F000000, 0x3FC00000, 0x40200000, 0x3F7FFFFF, 0x4F000000, 0xCF000000, 0x4F800000, 0x4EFFFFFF,
        0x477FE000, 0x477FF000, 0x33800000, 0x38800000, 0x387FC000, 0x387FFFFF, 0x47FFE000, 0x47FFF000, 0x47000000,
        0xC7000100, 0x7C007C01, 0x7E01FC00, 0x03FF8001 };
    u64 x = rng();
    switch (x >> 61)
    {
        case 0:
        case 1: return kSpecial[(x & 0xFFFF) % std::size(kSpecial)];
        case 2: return w((float)(i32)x);
        case 3:
        case 4: return ((u32)x & 0x807FFFFF) | (u32)(112 + (x >> 40) % 32) << 23; // ordinary numbers
        case 5: return w((float)(int16_t)x / 2);
        case 6: return ((u32)x & 0x80FFFFFF) | (u32)((x >> 40) % 60) << 23; // small ones
        default: return (u32)x;
    }
}

int run(const char* path, int states)
{
    std::ifstream file(path, std::ios::binary);
    std::vector<char> code((std::istreambuf_iterator<char>(file)), {});
    if (code.size() < tests.size() * kSlot)
    {
        printf("%s is too short\n", path);
        return 2;
    }
    auto cpu = std::make_unique<Cpu>();
    NoIo io;
    cpu->io = &io;
    // The code runs from SDRAM, there is more room. Branch targets outside are never executed.
    const u32 base = Cpu::kSdramBase + 0x200000;
    memcpy(cpu->hostPointer(base, (u32)code.size()), code.data(), code.size());
    std::vector<u8> memory(kDataSize);
    u8* ours = cpu->hostPointer(kData, kDataSize);
    for (u32 i = 0; i < kDataSize; i++)
        ours[i] = memory[i] = (u8)rng();

    u64 count = 0;
    std::map<const Form*, std::pair<u64, std::string>> failed;
    for (size_t t = 0; t < tests.size(); t++)
    {
        const Form& form = *tests[t].form;
        const Args& a = tests[t].args;
        for (int k = 0; k < states; k++)
        {
            Model m = {};
            m.mem = &memory;
            for (u32& x : m.r)
                x = randomWord();
            m.r[13] = kMiddle + (rng() & 0xFC);
            if (form.memory)
            {
                m.r[a.n] = kMiddle + (rng() & 0xFF);
                m.r[a.m] = rng() & 0xFF;
                if (form.aligned)
                    m.r[a.n] &= ~3u;
            }
            u32 f5 = (u32)rng();
            m.n = f5 & 1, m.z = f5 & 2, m.c = f5 & 4, m.v = f5 & 8, m.q = f5 & 16;
            m.ge = f5 >> 5 & 15;
            for (u32& x : m.s)
                x = form.floats ? randomFloat() : randomWord();
            m.fpscr = (k & 1) ? (u32)rng() & 0xF7C0009F : 0;
            m.pc = base + (u32)t * kSlot;
            Model before = m;

            Cpu& c = *cpu;
            memcpy(c.r, m.r, sizeof(c.r));
            c.npc = m.pc;
            c.setApsr((u32)m.n << 31 | (u32)m.z << 30 | (u32)m.c << 29 | (u32)m.v << 28 | (u32)m.q << 27);
            c.ge = m.ge;
            c.itstate = 0;
            c.sMask = 3;
            c.ipsr = 0;
            c.control = 4;
            c.cpacr = 0xF00000;
            memcpy(c.s, m.s, sizeof(c.s));
            c.fpscr = m.fpscr;
            c.exclusive = false;
            for (int i = 0; i < Cpu::kNumExceptions; i++)
                c.pending[i] = c.active[i] = false;
            c.numPending = 0;
            c.faultCount = 1000; // keeps it quiet

            // The assembler picks the length, so the model gets the end from the code.
            u64 done = c.instructions;
            for (int i = 0; i < form.steps; i++)
                c.run(c.cycles + 1);
            u32 length = 0;
            for (int i = 0; i < form.steps; i++)
            {
                u16 h;
                memcpy(&h, &code[t * kSlot + length], 2);
                length += (h >> 11) >= 29 ? 4 : 2;
            }
            m.next = m.pc + length;
            form.model(m, a);
            count++;

            std::string what;
            char line[200];
            auto differ = [&](const std::string& name, u32 was, u32 is, u32 wanted) {
                if (is == wanted)
                    return;
                snprintf(line, sizeof(line), " %s was %08X is %08X not %08X;", name.c_str(), was, is, wanted);
                what += line;
            };
            if (c.faultCount != 1000)
                what += " fault;";
            if (c.instructions - done != (u64)form.steps)
                what += " wrong number of steps;";
            for (int i = 0; i < 15; i++)
                differ("r" + std::to_string(i), before.r[i], c.r[i], m.r[i]);
            differ("pc", before.pc, c.npc, m.next);
            u32 flags = (u32)m.n << 31 | (u32)m.z << 30 | (u32)m.c << 29 | (u32)m.v << 28 | (u32)m.q << 27 | m.ge << 16;
            differ("apsr", 0, c.xpsr() & ~(1u << 24), flags);
            for (int i = 0; i < 32; i++)
                differ("s" + std::to_string(i), before.s[i], c.s[i], m.s[i]);
            differ("fpscr", before.fpscr, c.fpscr, m.fpscr);
            if (memcmp(ours, memory.data(), kDataSize))
            {
                what += " memory;";
                memcpy(ours, memory.data(), kDataSize);
            }
            if (what.empty())
                continue;
            if (form.floats && a.sn >= 0)
            {
                snprintf(line, sizeof(line), " n=%08X m=%08X", before.s[a.sn], before.s[a.sm]);
                what += line;
            }
            auto& entry = failed[&form];
            if (!entry.first++)
                entry.second = tests[t].text + " ->" + what;
        }
    }
    printf("%zu instruction forms, %zu encodings, %llu comparisons\n", forms.size(), tests.size(),
           (unsigned long long)count);
    for (auto& [form, e] : failed)
        printf("FAILED %5llu x  %s\n", (unsigned long long)e.first, e.second.c_str());
    printf("%zu of %zu forms failed\n", failed.size(), forms.size());
    return failed.empty() ? 0 : 1;
}

//---------------------------------------------------------------- undefined opcodes

std::vector<std::pair<u16, u16>> opcodeList()
{
    std::vector<std::pair<u16, u16>> list;
    for (u32 h = 0; h < 0xE800; h++)
        list.push_back({ (u16)h, 0xBF00 });
    std::mt19937_64 r(99);
    for (int i = 0; i < 400000; i++)
    {
        u64 x = r();
        u32 h1 = 0xE800 + (u32)(x % 0x1800), h2 = (u32)(x >> 32) & 0xFFFF;
        if ((h1 & 0xEC00) == 0xEC00 && i % 4)
            h1 &= ~0x1000u, h2 = (h2 & ~0xE00u) | 0xA00;
        if ((h1 & 0xFF00) == 0xFA00)
            h2 |= 0xF000;
        list.push_back({ (u16)h1, (u16)h2 });
    }
    return list;
}
int writeOpcodes(const char* path)
{
    std::ofstream out(path, std::ios::binary);
    for (auto [h1, h2] : opcodeList())
    {
        u16 slot[4] = { h1, h2, 0xBF00, 0xBF00 };
        out.write((const char*)slot, 8);
    }
    return 0;
}
int compareUndefined(const char* path)
{
    auto list = opcodeList();
    std::vector<std::string> text(list.size());
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line))
    {
        char* end;
        u32 address = (u32)strtoul(line.c_str(), &end, 16);
        if (*end != ':' || address % 8 || address / 8 >= list.size())
            continue;
        std::string t = end + 1;
        t.erase(0, t.find_first_not_of(" \t"));
        std::replace(t.begin(), t.end(), '\t', ' ');
        text[address / 8] = t;
    }
    auto cpu = std::make_unique<Cpu>();
    std::map<std::string, std::pair<int, std::string>> groups;
    int compared = 0;
    Op probe;
    u32 address = Cpu::kSramBase;
    memset(cpu->hostPointer(address, 8), 0xFF, 8); // FFFF FFFF is undefined
    StepFn undefined = decode(*cpu, address, probe);
    for (size_t i = 0; i < list.size(); i++)
    {
        if (text[i].empty())
            continue;
        u16 code[2] = { list[i].first, list[i].second };
        memcpy(cpu->hostPointer(address, 4), code, 4);
        Op op;
        bool ours = decode(*cpu, address, op) == undefined, theirs = text[i].starts_with("<unknown>");
        compared++;
        if (ours == theirs)
            continue;
        char key[80], example[200];
        std::string name = text[i].substr(0, text[i].find(' '));
        if (code[0] < 0xE800)
            snprintf(key, sizeof(key), "%04X      %s", code[0] & 0xFF00, name.c_str());
        else
            snprintf(key, sizeof(key), "%04X %s", code[0] & 0xFFF0, name.c_str());
        snprintf(example, sizeof(example), "%04X %04X  %s", code[0], code[1], text[i].c_str());
        auto& g = groups[std::string(ours ? "undefined only here:  " : "undefined only there: ") + key];
        if (!g.first++)
            g.second = example;
    }
    printf("%d opcodes compared with the disassembler, %zu groups differ\n", compared, groups.size());
    for (auto& [key, g] : groups)
        printf("%6d  %s   e.g. %s\n", g.first, key.c_str(), g.second.c_str());
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    std::string mode = argc > 2 ? argv[1] : "";
    if (mode == "--opcodes")
        return writeOpcodes(argv[2]);
    if (mode == "--undefined")
        return compareUndefined(argv[2]);
    makeTests(24);
    if (mode == "--emit")
    {
        std::ofstream out(argv[2]);
        out << ".syntax unified\n.thumb\n.text\n";
        for (const Test& t : tests)
            out << " " << t.text << "\n .balign " << kSlot << "\n";
        return out ? 0 : 1;
    }
    if (mode == "--run")
        return run(argv[2], argc > 3 ? atoi(argv[3]) : 200);
    printf("usage: instructions --emit|--run|--opcodes|--undefined <file>\n");
    return 2;
}
