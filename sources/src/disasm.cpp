// Thumb-2 disassembler; see disasm.h. Follows the encoding tables of the
// ARMv7-M manual, separately from the decoder of the emulator (thumb.cpp).
// Codes the manual calls unpredictable are shown as what they look like, because
// the core (and the emulated one) executes them as well.
#include "disasm.h"

#include <algorithm>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

namespace
{
const char* const kReg[16] = { "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc" };
const char* const kCond[16] = { "eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "", "" };
const char* const kShift[4] = { "lsl", "lsr", "asr", "ror" };

uint32_t bits(uint32_t v, int high, int low) { return (v >> low) & ((2u << (high - low)) - 1); }
int32_t signExtend(uint32_t v, int width) { return (int32_t)(v << (32 - width)) >> (32 - width); }

struct Writer
{
    Disassembled out;
    uint32_t pc;
    bool inIt = false;
    const char* cond = ""; // of the IT block

    // "%" formats: the mnemonic gets the condition of the IT block, then the suffix.
    void op(const char* name, const char* suffix, const char* format, ...)
    {
        char operands[160];
        va_list args;
        va_start(args, format);
        vsnprintf(operands, sizeof(operands), format, args);
        va_end(args);
        out.text = std::string(name) + cond + suffix;
        if (*operands)
            out.text += std::string("\t") + operands;
        out.known = true;
    }
    void target(uint32_t address, Disassembled::Kind kind)
    {
        out.kind = kind;
        out.hasTarget = true;
        out.target = address;
    }
    void literal(uint32_t address)
    {
        out.hasTarget = out.literal = true;
        out.target = address;
    }
};

std::string number(int64_t v)
{
    char t[24];
    if (v < 0)
        snprintf(t, sizeof(t), "#-0x%llx", (unsigned long long)-v);
    else
        snprintf(t, sizeof(t), "#0x%llx", (unsigned long long)v);
    return t;
}
// "[rn, #off]"; negativeZero: a subtracted offset of 0 is written out
std::string memory(uint32_t rn, uint32_t offset, bool add = true)
{
    std::string s = std::string("[") + kReg[rn];
    if (offset || !add)
        s += add ? ", " + number(offset) : offset ? ", " + number(-(int64_t)offset) : ", #-0x0";
    return s + "]";
}
std::string registerList(uint32_t mask)
{
    std::string s = "{";
    for (int i = 0; i < 16; i++)
        if (mask >> i & 1)
            s += (s.size() > 1 ? std::string(", ") : std::string()) + kReg[i];
    return s + "}";
}
// ", lsl #3" for a shifted register, nothing for a plain one
std::string shifted(uint32_t type, uint32_t amount)
{
    if (!type && !amount)
        return "";
    if (type == 3 && !amount)
        return ", rrx";
    return std::string(", ") + kShift[type] + " #" + std::to_string(amount ? amount : 32);
}
uint32_t expandImm(uint32_t imm12)
{
    uint32_t b = imm12 & 0xFF;
    if (imm12 >> 10)
        return std::rotr(0x80u | (imm12 & 0x7F), (int)(imm12 >> 7));
    switch (imm12 >> 8)
    {
        case 0: return b;
        case 1: return b | b << 16;
        case 2: return b << 8 | b << 24;
        default: return b * 0x01010101u;
    }
}
const char* barrierOption(uint32_t v)
{
    static const char* const kOptions[16] = { "#0x0", "oshld", "oshst", "osh", "#0x4", "nshld", "nshst", "nsh",
                                              "#0x8", "ishld", "ishst", "ish", "#0xc", "ld",    "st",    "sy" };
    return kOptions[v & 15];
}
const char* systemRegister(uint32_t v)
{
    switch (v)
    {
        case 0: return "apsr";
        case 1: return "iapsr";
        case 2: return "eapsr";
        case 3: return "xpsr";
        case 5: return "ipsr";
        case 6: return "epsr";
        case 7: return "iepsr";
        case 8: return "msp";
        case 9: return "psp";
        case 16: return "primask";
        case 17: return "basepri";
        case 18: return "basepri_max";
        case 19: return "faultmask";
        case 20: return "control";
        default: return nullptr;
    }
}

//---------------------------------------------------------------- 16 bits

void hint(Writer& w, uint32_t n, const char* suffix)
{
    static const char* const kNames[] = { "nop", "yield", "wfe", "wfi", "sev" };
    if (n < 5)
        w.op(kNames[n], suffix, "");
    else
        w.op("hint", suffix, "%s", number(n).c_str());
}

void narrow(Writer& w, uint32_t h, uint8_t& it)
{
    const char* a = kReg[h & 7];
    const char* b = kReg[bits(h, 5, 3)];
    const char* c = kReg[bits(h, 8, 6)];
    const char* high = kReg[bits(h, 10, 8)];
    const char* s = w.inIt ? "" : "s"; // the flags change only outside of IT blocks
    auto flagged = [&](const char* name) { return std::string(name) + s; };
    uint32_t pcBase = (w.pc + 4) & ~3u, imm8 = h & 0xFF;
    switch (h >> 11)
    {
        case 0:
        case 1:
        case 2:
        {
            uint32_t type = h >> 11, n = bits(h, 10, 6);
            if (!type && !n)
                w.op(w.inIt ? "mov" : "movs", "", "%s, %s", a, b);
            else
                w.op(flagged(kShift[type]).c_str(), "", "%s, %s, %s", a, b, number(n ? n : 32).c_str());
            return;
        }
        case 3:
            if (h & 0x400)
                w.op(flagged(h & 0x200 ? "sub" : "add").c_str(), "", "%s, %s, %s", a, b, number(bits(h, 8, 6)).c_str());
            else
                w.op(flagged(h & 0x200 ? "sub" : "add").c_str(), "", "%s, %s, %s", a, b, c);
            return;
        case 4: w.op(flagged("mov").c_str(), "", "%s, %s", high, number(imm8).c_str()); return;
        case 5: w.op("cmp", "", "%s, %s", high, number(imm8).c_str()); return;
        case 6: w.op(flagged("add").c_str(), "", "%s, %s", high, number(imm8).c_str()); return;
        case 7: w.op(flagged("sub").c_str(), "", "%s, %s", high, number(imm8).c_str()); return;
        case 8:
        {
            if (!(h & 0x400))
            {
                static const char* const kNames[16] = { "and", "eor", "lsl", "lsr", "asr", "adc", "sbc", "ror",
                                                        "tst", "rsb", "cmp", "cmn", "orr", "mul", "bic", "mvn" };
                uint32_t o = bits(h, 9, 6);
                if (o == 8 || o == 10 || o == 11)
                    w.op(kNames[o], "", "%s, %s", a, b);
                else if (o == 9)
                    w.op(flagged("rsb").c_str(), "", "%s, %s, #0x0", a, b);
                else if (o == 13)
                    w.op(flagged("mul").c_str(), "", "%s, %s, %s", a, b, a);
                else
                    w.op(flagged(kNames[o]).c_str(), "", "%s, %s", a, b);
                return;
            }
            uint32_t rd = (h & 7) | (h >> 4 & 8), rm = bits(h, 6, 3);
            switch (bits(h, 9, 8))
            {
                case 0:
                    if (rm == 13)
                        w.op("add", "", "%s, sp, %s", kReg[rd], kReg[rd]);
                    else
                        w.op("add", "", "%s, %s", kReg[rd], kReg[rm]);
                    if (rd == 15)
                        w.out.kind = Disassembled::kBranch;
                    return;
                case 1:
                    w.op("cmp", "", "%s, %s", kReg[rd], kReg[rm]);
                    return;
                case 2:
                    w.op("mov", "", "%s, %s", kReg[rd], kReg[rm]);
                    if (rd == 15)
                        w.out.kind = rm == 14 ? Disassembled::kReturn : Disassembled::kBranch;
                    return;
                default:
                    w.op(h & 0x80 ? "blx" : "bx", "", "%s", kReg[rm]);
                    w.out.kind = h & 0x80 ? Disassembled::kCall : rm == 14 ? Disassembled::kReturn : Disassembled::kBranch;
                    return;
            }
        }
        case 9:
            w.op("ldr", "", "%s, [pc, %s]", high, number(imm8 * 4).c_str());
            w.literal(pcBase + imm8 * 4);
            return;
        case 10:
        case 11:
        {
            static const char* const kNames[8] = { "str", "strh", "strb", "ldrsb", "ldr", "ldrh", "ldrb", "ldrsh" };
            w.op(kNames[bits(h, 11, 9)], "", "%s, [%s, %s]", a, b, c);
            return;
        }
        case 12:
        case 13:
        case 14:
        case 15:
        case 16:
        case 17:
        {
            static const char* const kNames[6] = { "str", "ldr", "strb", "ldrb", "strh", "ldrh" };
            uint32_t k = (h >> 11) - 12;
            w.op(kNames[k], "", "%s, %s", a, memory(bits(h, 5, 3), bits(h, 10, 6) << (k < 2 ? 2 : k < 4 ? 0 : 1)).c_str());
            return;
        }
        case 18:
        case 19: w.op(h & 0x800 ? "ldr" : "str", "", "%s, %s", high, memory(13, imm8 * 4).c_str()); return;
        case 20:
            w.op("adr", "", "%s, %s", high, number(imm8 * 4).c_str());
            w.literal(pcBase + imm8 * 4);
            return;
        case 21: w.op("add", "", "%s, sp, %s", high, number(imm8 * 4).c_str()); return;
        case 22:
        case 23:
            if ((h & 0xF500) == 0xB100)
            {
                uint32_t to = w.pc + 4 + (bits(h, 7, 3) << 1) + ((h >> 9 & 1) << 6);
                w.cond = "";
                w.op(h & 0x800 ? "cbnz" : "cbz", "", "%s, 0x%x", a, to);
                w.target(to, Disassembled::kBranch);
                return;
            }
            switch (bits(h, 11, 8))
            {
                case 0: w.op(h & 0x80 ? "sub" : "add", "", "sp, %s", number((h & 0x7F) * 4).c_str()); return;
                case 2:
                {
                    static const char* const kNames[4] = { "sxth", "sxtb", "uxth", "uxtb" };
                    w.op(kNames[bits(h, 7, 6)], "", "%s, %s", a, b);
                    return;
                }
                case 4:
                case 5: w.op("push", "", "%s", registerList(imm8 | (h & 0x100) << 6).c_str()); return;
                case 6:
                    if ((h & 0xE8) == 0x60)
                    {
                        static const char* const kFlags[8] = { "none", "f", "i", "if", "a", "af", "ai", "aif" };
                        w.op(h & 0x10 ? "cpsid" : "cpsie", "", "%s", kFlags[h & 7]);
                    }
                    return;
                case 10:
                {
                    static const char* const kNames[4] = { "rev", "rev16", nullptr, "revsh" };
                    if (const char* name = kNames[bits(h, 7, 6)])
                        w.op(name, "", "%s, %s", a, b);
                    return;
                }
                case 12:
                case 13:
                    w.op("pop", "", "%s", registerList(imm8 | (h & 0x100) << 7).c_str());
                    if (h & 0x100)
                        w.out.kind = Disassembled::kReturn;
                    return;
                case 14:
                    w.cond = "";
                    w.op("bkpt", "", "%s", number(imm8).c_str());
                    return;
                case 15:
                {
                    if (!(h & 15))
                        return hint(w, h >> 4 & 15, "");
                    uint32_t first = bits(h, 7, 4), mask = h & 15;
                    std::string name = "it";
                    for (int i = 3; i > std::countr_zero(mask); i--)
                        name += (mask >> i & 1) == (first < 14 ? first & 1 : 0) ? 't' : 'e';
                    w.cond = "";
                    w.op(name.c_str(), "", "%s", first >= 14 ? "al" : kCond[first]);
                    it = (uint8_t)h;
                    return;
                }
                default: return;
            }
        case 24:
        case 25:
        {
            bool load = h & 0x800;
            uint32_t rn = bits(h, 10, 8);
            if (!imm8)
                return;
            w.op(load ? "ldm" : "stm", "", "%s%s, %s", kReg[rn], load && (h >> rn & 1) ? "" : "!", registerList(imm8).c_str());
            return;
        }
        case 26:
        case 27:
        {
            uint32_t cond = bits(h, 11, 8);
            if (cond == 15)
                w.op("svc", "", "%s", number(imm8).c_str());
            else if (cond == 14)
            {
                w.cond = "";
                w.op("udf", "", "%s", number(imm8).c_str());
            }
            else
            {
                uint32_t to = w.pc + 4 + (uint32_t)signExtend(imm8 << 1, 9);
                w.cond = kCond[cond];
                w.op("b", "", "0x%x", to);
                w.target(to, Disassembled::kBranch);
            }
            return;
        }
        case 28:
        {
            uint32_t to = w.pc + 4 + (uint32_t)signExtend((h & 0x7FF) << 1, 12);
            w.op("b", "", "0x%x", to);
            w.target(to, Disassembled::kBranch);
            return;
        }
        default: return;
    }
}

//---------------------------------------------------------------- floating point

std::string vfpList(uint32_t first, uint32_t count, bool dbl)
{
    std::string s = "{";
    for (uint32_t i = 0; i < count && i < 32; i++)
        s += (i ? ", " : "") + std::string(dbl ? "d" : "s") + std::to_string(first + i);
    return s + "}";
}

void vfp(Writer& w, uint32_t h1, uint32_t h2)
{
    bool dbl = h2 & 0x100, load = h1 & 0x10;
    uint32_t D = h1 >> 6 & 1, vd = bits(h2, 15, 12), rn = h1 & 15, rt = vd;
    uint32_t sd = vd << 1 | D, sn = rn << 1 | (h2 >> 7 & 1), sm = (h2 & 15) << 1 | (h2 >> 5 & 1);
    uint32_t dd = D << 4 | vd, dm = (h2 >> 5 & 1) << 4 | (h2 & 15);
    if ((h1 & 0xFE00) == 0xEC00)
    {
        bool p = h1 & 0x100, u = h1 & 0x80, back = h1 & 0x20;
        uint32_t imm8 = h2 & 0xFF, first = dbl ? dd : sd;
        if (!p && !u && !back)
        {
            if (!(h1 & 0x40) || (h2 & 0xD0) != 0x10)
                return;
            std::string fp = dbl ? "d" + std::to_string(dm) : "s" + std::to_string(sm) + ", s" + std::to_string(sm + 1);
            if (dbl ? dm > 15 : sm > 30)
                return;
            if (load)
                w.op("vmov", "", "%s, %s, %s", kReg[rt], kReg[rn], fp.c_str());
            else
                w.op("vmov", "", "%s, %s, %s", fp.c_str(), kReg[rt], kReg[rn]);
            return;
        }
        if ((back && p == u) || (dbl && first > 15))
            return;
        if (p && !back)
        {
            w.op(load ? "vldr" : "vstr", "", "%c%u, %s", dbl ? 'd' : 's', first, memory(rn, imm8 * 4, u).c_str());
            if (rn == 15)
                w.literal(((w.pc + 4) & ~3u) + (u ? imm8 * 4 : 0u - imm8 * 4));
            return;
        }
        uint32_t count = dbl ? imm8 >> 1 : imm8;
        if (!count)
            return;
        count = std::min(count, (dbl ? 16u : 32u) - first);
        std::string list = vfpList(first, count, dbl);
        if (dbl && (imm8 & 1)) // FLDMX, FSTMX: the old form with one more word
            w.op(load ? (p ? "fldmdbx" : "fldmiax") : (p ? "fstmdbx" : "fstmiax"), "", "%s%s, %s", kReg[rn], back ? "!" : "", list.c_str());
        else if (rn == 13 && back && load == u)
            w.op(load ? "vpop" : "vpush", "", "%s", list.c_str());
        else
            w.op(load ? (p ? "vldmdb" : "vldmia") : (p ? "vstmdb" : "vstmia"), "", "%s%s, %s", kReg[rn], back ? "!" : "", list.c_str());
        return;
    }
    if (h2 & 0x10) // one register to or from the core
    {
        uint32_t o = bits(h1, 7, 5);
        if (!dbl && o == 0)
        {
            if (load)
                w.op("vmov", "", "%s, s%u", kReg[rt], sn);
            else
                w.op("vmov", "", "s%u, %s", sn, kReg[rt]);
        }
        else if (!dbl && o == 7 && rn == 1)
        {
            if (load)
                w.op("vmrs", "", "%s, fpscr", rt == 15 ? "APSR_nzcv" : kReg[rt]);
            else
                w.op("vmsr", "", "fpscr, %s", kReg[rt]);
        }
        else if (dbl && !(o & 6) && !(h2 & 0x60) && !(h2 & 0x80))
        {
            if (load)
                w.op("vmov", ".32", "%s, d%u[%u]", kReg[rt], rn, o & 1);
            else
                w.op("vmov", ".32", "d%u[%u], %s", rn, o & 1, kReg[rt]);
        }
        return;
    }
    if (dbl)
        return; // no double precision arithmetic on this core
    bool op6 = h2 & 0x40;
    auto three = [&](const char* name) { w.op(name, ".f32", "s%u, s%u, s%u", sd, sn, sm); };
    switch (bits(h1, 7, 4) & 11)
    {
        case 0: three(op6 ? "vmls" : "vmla"); return;
        case 1: three(op6 ? "vnmla" : "vnmls"); return;
        case 2: three(op6 ? "vnmul" : "vmul"); return;
        case 3: three(op6 ? "vsub" : "vadd"); return;
        case 8:
            if (!op6)
                three("vdiv");
            return;
        case 9: three(op6 ? "vfnma" : "vfnms"); return;
        case 10: three(op6 ? "vfms" : "vfma"); return;
        default: break;
    }
    if (!op6)
    {
        uint32_t imm8 = rn << 4 | (h2 & 15);
        float v = std::bit_cast<float>((imm8 & 0x80) << 24 | (imm8 & 0x40 ? 0x3E000000u : 0x40000000u) | (imm8 & 0x3F) << 19);
        w.op("vmov", ".f32", "s%u, #%e", sd, (double)v);
        return;
    }
    bool top = h2 & 0x80;
    auto two = [&](const char* name, const char* suffix) { w.op(name, suffix, "s%u, s%u", sd, sm); };
    switch (rn)
    {
        case 0: two(top ? "vabs" : "vmov", ".f32"); return;
        case 1: two(top ? "vsqrt" : "vneg", ".f32"); return;
        case 2: two(top ? "vcvtt" : "vcvtb", ".f32.f16"); return;
        case 3: two(top ? "vcvtt" : "vcvtb", ".f16.f32"); return;
        case 4: two(top ? "vcmpe" : "vcmp", ".f32"); return;
        case 5: w.op(top ? "vcmpe" : "vcmp", ".f32", "s%u, #0", sd); return;
        case 6: two("vrintr", ".f32"); w.out = { {}, 4 }; return; // only from ARMv8-M on
        case 8: two("vcvt", top ? ".f32.s32" : ".f32.u32"); return;
        case 12: two(top ? "vcvt" : "vcvtr", ".u32.f32"); return;
        case 13: two(top ? "vcvt" : "vcvtr", ".s32.f32"); return;
        case 10:
        case 11:
        case 14:
        case 15:
        {
            int fraction = (int)(top ? 32 : 16) - (int)sm;
            std::string type = std::string(rn & 1 ? "u" : "s") + (top ? "32" : "16");
            std::string suffix = rn & 4 ? "." + type + ".f32" : ".f32." + type;
            w.op("vcvt", suffix.c_str(), "s%u, s%u, #%d", sd, sd, fraction);
            return;
        }
        default: return;
    }
}

//---------------------------------------------------------------- 32 bits

// Data processing with a shifted register or a modified immediate as last operand
void dataProcessing(Writer& w, uint32_t o, bool s, uint32_t rd, uint32_t rn, const std::string& operand, bool immediate)
{
    struct
    {
        const char* name;
        const char* wide; // ".w" when a 16-bit form exists
    } n;
    const char* last = operand.c_str();
    auto compare = [&](const char* name, bool wide) {
        w.op(name, wide ? ".w" : "", "%s, %s", kReg[rn], last);
    };
    switch (o)
    {
        case 0: n = { "and", immediate ? "" : ".w" }; break;
        case 1: n = { "bic", immediate ? "" : ".w" }; break;
        case 2: n = { "orr", immediate ? "" : ".w" }; break;
        case 3: n = { "orn", "" }; break;
        case 4: n = { "eor", immediate ? "" : ".w" }; break;
        case 8: n = { "add", ".w" }; break;
        case 10: n = { "adc", immediate ? "" : ".w" }; break;
        case 11: n = { "sbc", immediate ? "" : ".w" }; break;
        case 13: n = { "sub", ".w" }; break;
        case 14: n = { "rsb", immediate ? ".w" : "" }; break;
        default: return;
    }
    if (rd == 15 && s)
    {
        switch (o)
        {
            case 0: compare("tst", true); return;
            case 4: compare("teq", true); return;
            case 8: compare("cmn", true); return;
            case 13: compare("cmp", true); return;
            default: break;
        }
    }
    std::string name = n.name;
    if (rn == 15 && (o == 2 || o == 3))
    {
        if (o == 3)
            w.op(s ? "mvns" : "mvn", immediate ? "" : ".w", "%s, %s", kReg[rd], last);
        else if (size_t comma = operand.find(", "); comma != std::string::npos && !immediate)
        {
            // A move with a shift has the name of the shift: "lsl.w r0, r1, #0x2"
            std::string reg = operand.substr(0, comma), shift = operand.substr(comma + 2);
            if (shift == "rrx")
                w.op(s ? "rrxs" : "rrx", "", "%s, %s", kReg[rd], reg.c_str());
            else
                w.op((shift.substr(0, 3) + (s ? "s" : "")).c_str(), ".w", "%s, %s, %s", kReg[rd], reg.c_str(),
                     number(atoi(shift.c_str() + 5)).c_str());
        }
        else
            w.op(s ? "movs" : "mov", ".w", "%s, %s", kReg[rd], last);
        return;
    }
    w.op((name + (s ? "s" : "")).c_str(), n.wide, "%s, %s, %s", kReg[rd], kReg[rn], last);
}

void loadStore(Writer& w, uint32_t h1, uint32_t h2)
{
    uint32_t size = bits(h1, 6, 5), rn = h1 & 15, rt = h2 >> 12;
    bool load = h1 & 0x10, isSigned = h1 & 0x100;
    if (size == 3 || (size == 2 && isSigned) || (!load && (isSigned || rn == 15)))
        return;
    static const char* const kSize[3] = { "b", "h", "" };
    std::string name = std::string(load ? "ldr" : "str") + (isSigned ? "s" : "") + kSize[size];
    bool preload = load && rt == 15 && size != 2 && (rn == 15 || (h1 & 0x80) || !(h2 & 0x800) || (h2 & 0x700) == 0x400);
    const char* hintName = isSigned ? "pli" : size && rn != 15 ? "pldw" : "pld";
    if (preload && isSigned && size)
        return;
    if (load && rt == 15 && size == 2)
        w.out.kind = Disassembled::kBranch;
    if (load && rn == 15)
    {
        uint32_t off = h2 & 0xFFF;
        bool add = h1 & 0x80;
        std::string at = !off && add ? "[pc]" : memory(15, off, add);
        if (preload)
            w.op(hintName, "", "%s", at.c_str());
        else
            w.op(name.c_str(), ".w", "%s, %s", kReg[rt], at.c_str());
        w.literal(((w.pc + 4) & ~3u) + (add ? off : 0u - off));
        return;
    }
    std::string at;
    const char* suffix = ".w";
    if (h1 & 0x80)
        at = memory(rn, h2 & 0xFFF);
    else if (h2 & 0x800)
    {
        bool p = h2 & 0x400, u = h2 & 0x200, back = h2 & 0x100;
        uint32_t imm = h2 & 0xFF;
        if (!p && !back)
            return;
        suffix = "";
        if (p && u && !back) // unprivileged
        {
            name += "t";
            at = memory(rn, imm);
        }
        else if (!p)
            at = std::string("[") + kReg[rn] + "], " + (u ? number(imm) : imm ? number(-(int64_t)imm) : "#-0x0");
        else if (back)
            at = std::string("[") + kReg[rn] + ", " + (u ? number(imm) : imm ? number(-(int64_t)imm) : "#-0x0") + "]!";
        else
            at = memory(rn, imm, false);
        if (rt == 15 && load && rn == 13 && !p && u && imm == 4)
            w.out.kind = Disassembled::kReturn; // POP {PC}
    }
    else
    {
        if (h2 & 0x7C0)
            return;
        at = std::string("[") + kReg[rn] + ", " + kReg[h2 & 15] + shifted(0, bits(h2, 5, 4)) + "]";
    }
    if (preload)
        w.op(hintName, "", "%s", at.c_str());
    else
        w.op(name.c_str(), suffix, "%s, %s", kReg[rt], at.c_str());
}

void multiplyAndMore(Writer& w, uint32_t h1, uint32_t h2)
{
    uint32_t rn = h1 & 15, ra = h2 >> 12, rd = bits(h2, 11, 8), op2 = bits(h2, 7, 4), rm = h2 & 15;
    const char *d = kReg[rd], *n = kReg[rn], *m = kReg[rm], *a = kReg[ra];
    if (!(h1 & 0x100))
    {
        if (ra != 15)
            return;
        uint32_t o = bits(h1, 7, 4);
        if (!op2 && o < 8)
        {
            w.op((std::string(kShift[o >> 1]) + (o & 1 ? "s" : "")).c_str(), ".w", "%s, %s, %s", d, n, m);
            return;
        }
        if ((op2 & 8) && o < 6)
        {
            static const char* const kPlain[6] = { "sxth", "uxth", "sxtb16", "uxtb16", "sxtb", "uxtb" };
            static const char* const kAdd[6] = { "sxtah", "uxtah", "sxtab16", "uxtab16", "sxtab", "uxtab" };
            std::string turn = (op2 & 3) ? ", ror #" + std::to_string((op2 & 3) * 8) : "";
            if (rn == 15)
                w.op(kPlain[o], o == 2 || o == 3 ? "" : ".w", "%s, %s%s", d, m, turn.c_str());
            else
                w.op(kAdd[o], "", "%s, %s, %s%s", d, n, m, turn.c_str());
            return;
        }
        if (o >= 8 && !(op2 & 8))
        {
            static const char* const kPrefix[8] = { "s", "q", "sh", nullptr, "u", "uq", "uh", nullptr };
            static const char* const kNames[8] = { "add8", "add16", "asx", nullptr, "sub8", "sub16", "sax", nullptr };
            if (kPrefix[op2] && kNames[o & 7])
                w.op((std::string(kPrefix[op2]) + kNames[o & 7]).c_str(), "", "%s, %s, %s", d, n, m);
            return;
        }
        if (o >= 8 && (op2 & 12) == 8)
        {
            static const char* const kSaturating[4] = { "qadd", "qdadd", "qsub", "qdsub" };
            static const char* const kReverse[4] = { "rev", "rev16", "rbit", "revsh" };
            uint32_t k = op2 & 3;
            if (o == 8)
                w.op(kSaturating[k], "", "%s, %s, %s", d, m, n);
            else if (o == 9)
                w.op(kReverse[k], k == 2 ? "" : ".w", "%s, %s", d, m);
            else if (o == 10 && !k)
                w.op("sel", "", "%s, %s, %s", d, n, m);
            else if (o == 11 && !k)
                w.op("clz", "", "%s, %s", d, m);
        }
        return;
    }
    static const char* const kHalves[4] = { "bb", "bt", "tb", "tt" };
    uint32_t o = bits(h1, 6, 4);
    auto accumulate = [&](std::string with, std::string without) {
        if (ra == 15)
            w.op(without.c_str(), "", "%s, %s, %s", d, n, m);
        else
            w.op(with.c_str(), "", "%s, %s, %s, %s", d, n, m, a);
    };
    std::string x = op2 & 1 ? "x" : "", r = op2 & 1 ? "r" : "", half = op2 & 1 ? "t" : "b";
    if (!(h1 & 0x80))
    {
        static const uint8_t kLastOp2[8] = { 1, 3, 1, 1, 1, 1, 1, 0 };
        if (op2 > kLastOp2[o])
            return;
        switch (o)
        {
            case 0:
                if (op2)
                {
                    w.op("mls", "", "%s, %s, %s, %s", d, n, m, a);
                }
                else
                    accumulate("mla", "mul");
                return;
            case 1: accumulate(std::string("smla") + kHalves[op2], std::string("smul") + kHalves[op2]); return;
            case 2: accumulate("smlad" + x, "smuad" + x); return;
            case 3: accumulate("smlaw" + half, "smulw" + half); return;
            case 4: accumulate("smlsd" + x, "smusd" + x); return;
            case 5: accumulate("smmla" + r, "smmul" + r); return;
            case 6:
                w.op(("smmls" + r).c_str(), "", "%s, %s, %s, %s", d, n, m, a);
                return;
            default: accumulate("usada8", "usad8"); return;
        }
    }
    auto longMultiply = [&](const std::string& name) { w.op(name.c_str(), "", "%s, %s, %s, %s", a, d, n, m); };
    switch (o)
    {
        case 0:
            if (!op2)
                longMultiply("smull");
            return;
        case 1:
        case 3:
            if (op2 == 15 && ra == 15)
                w.op(o == 1 ? "sdiv" : "udiv", "", "%s, %s, %s", d, n, m);
            return;
        case 2:
            if (!op2)
                longMultiply("umull");
            return;
        case 4:
            if (!op2)
                longMultiply("smlal");
            else if ((op2 & 12) == 8)
                longMultiply(std::string("smlal") + kHalves[op2 & 3]);
            else if ((op2 & 14) == 12)
                longMultiply("smlald" + x);
            return;
        case 5:
            if ((op2 & 14) == 12)
                longMultiply("smlsld" + x);
            return;
        case 6:
            if (!op2)
                longMultiply("umlal");
            else if (op2 == 6)
                longMultiply("umaal");
            return;
        default: return;
    }
}

void branchesAndSystem(Writer& w, uint32_t h1, uint32_t h2)
{
    uint32_t sign = h1 >> 10 & 1, j1 = h2 >> 13 & 1, j2 = h2 >> 11 & 1;
    if (h2 & 0x5000)
    {
        if (!(h2 & 0x1000))
            return; // BLX to ARM code does not exist here
        uint32_t i1 = !(j1 ^ sign), i2 = !(j2 ^ sign);
        uint32_t to = w.pc + 4 +
                      (uint32_t)signExtend(sign << 24 | i1 << 23 | i2 << 22 | (h1 & 0x3FF) << 12 | (h2 & 0x7FF) << 1, 25);
        bool call = h2 & 0x4000;
        w.op(call ? "bl" : "b", call ? "" : ".w", "0x%x", to);
        w.target(to, call ? Disassembled::kCall : Disassembled::kBranch);
        return;
    }
    uint32_t cond = bits(h1, 9, 6);
    if (cond < 14)
    {
        uint32_t to = w.pc + 4 + (uint32_t)signExtend(sign << 20 | j2 << 19 | j1 << 18 | (h1 & 0x3F) << 12 | (h2 & 0x7FF) << 1, 21);
        w.cond = kCond[cond];
        w.op("b", ".w", "0x%x", to);
        w.target(to, Disassembled::kBranch);
        return;
    }
    uint32_t o = bits(h1, 10, 4), rn = h1 & 15, rd = bits(h2, 11, 8);
    if (o == 0x38 || o == 0x39)
    {
        const char* name = systemRegister(h2 & 0xFF);
        uint32_t mask = bits(h2, 11, 10);
        if (name && (h2 & 0xFF) <= 3 && !mask)
            return;
        if (!name) // a register this core does not have
        {
            w.op("msr", "", "%u, %s", h2 & 0xFF, kReg[rn]);
            return;
        }
        static const char* const kMask[4] = { "", "_g", "_nzcvq", "_nzcvqg" };
        w.op("msr", "", "%s%s, %s", name, (h2 & 0xFF) <= 3 ? kMask[mask] : "", kReg[rn]);
    }
    else if (o == 0x3E || o == 0x3F)
    {
        const char* name = systemRegister(h2 & 0xFF);
        if (name)
            w.op("mrs", "", "%s, %s", kReg[rd], name);
        else
            w.op("mrs", "", "%s, %u", kReg[rd], h2 & 0xFF);
    }
    else if (o == 0x3A && !(h2 & 0x700))
    {
        if ((h2 & 0xF0) == 0xF0)
            w.op("dbg", "", "#%u", h2 & 15);
        else
            hint(w, h2 & 0xFF, ".w");
    }
    else if (o == 0x3B)
    {
        switch (bits(h2, 7, 4))
        {
            case 2: w.op("clrex", "", ""); return;
            case 4: w.op("dsb", "", "%s", barrierOption(h2)); return;
            case 5: w.op("dmb", "", "%s", barrierOption(h2)); return;
            case 6: w.op("isb", "", "%s", (h2 & 15) == 15 ? "sy" : number(h2 & 15).c_str()); return;
            default: return;
        }
    }
    else if (o == 0x7F && (h2 & 0xF000) == 0xA000)
    {
        w.cond = "";
        w.op("udf", ".w", "%s", number((h1 & 15) << 12 | (h2 & 0xFFF)).c_str());
    }
}

void plainImmediate(Writer& w, uint32_t h1, uint32_t h2)
{
    uint32_t rn = h1 & 15, rd = bits(h2, 11, 8), low5 = h2 & 31;
    uint32_t imm12 = (h1 >> 10 & 1) << 11 | bits(h2, 14, 12) << 8 | (h2 & 0xFF);
    uint32_t imm5 = bits(h2, 14, 12) << 2 | bits(h2, 7, 6), o = bits(h1, 8, 4);
    const char *d = kReg[rd], *n = kReg[rn];
    switch (o)
    {
        case 0:
        case 10:
            if (rn == 15)
            {
                w.op("adr", ".w", "%s, %s", d, o ? (imm12 ? number(-(int64_t)imm12).c_str() : "#-0x0") : number(imm12).c_str());
                w.literal(((w.pc + 4) & ~3u) + (o ? 0u - imm12 : imm12));
            }
            else
                w.op(o ? "subw" : "addw", "", "%s, %s, %s", d, n, number(imm12).c_str());
            return;
        case 4: w.op("movw", "", "%s, %s", d, number(rn << 12 | imm12).c_str()); return;
        case 12: w.op("movt", "", "%s, %s", d, number(rn << 12 | imm12).c_str()); return;
        case 16:
        case 18:
        case 24:
        case 26:
        {
            bool isSigned = o < 20;
            if ((o & 2) && !imm5)
            {
                if (low5 < 16)
                    w.op(isSigned ? "ssat16" : "usat16", "", "%s, %s, %s", d, number(low5 + isSigned).c_str(), n);
                return;
            }
            w.op(isSigned ? "ssat" : "usat", "", "%s, %s, %s%s", d, number(low5 + isSigned).c_str(), n,
                 shifted(o & 2 ? 2 : 0, imm5).c_str());
            return;
        }
        case 20:
        case 28:
            if (o == 28 || imm5 + low5 < 32)
                w.op(o == 20 ? "sbfx" : "ubfx", "", "%s, %s, %s, %s", d, n, number(imm5).c_str(), number(low5 + 1).c_str());
            return;
        case 22:
            if (low5 < imm5)
                return;
            if (rn == 15)
                w.op("bfc", "", "%s, %s, %s", d, number(imm5).c_str(), number(low5 - imm5 + 1).c_str());
            else
                w.op("bfi", "", "%s, %s, %s, %s", d, n, number(imm5).c_str(), number(low5 - imm5 + 1).c_str());
            return;
        default: return;
    }
}

void multipleAndExclusive(Writer& w, uint32_t h1, uint32_t h2)
{
    uint32_t rn = h1 & 15, rt = h2 >> 12, rd = bits(h2, 11, 8), rm = h2 & 15;
    bool p = h1 & 0x100, u = h1 & 0x80, back = h1 & 0x20, load = h1 & 0x10;
    if (!(h1 & 0x40)) // load and store multiple
    {
        if (p == u || !h2)
            return;
        std::string list = registerList(h2);
        if (rn == 13 && back && load == u)
            w.op(load ? "pop" : "push", ".w", "%s", list.c_str());
        else
            w.op(load ? (p ? "ldmdb" : "ldm") : (p ? "stmdb" : "stm"), p ? "" : ".w", "%s%s, %s", kReg[rn], back ? "!" : "", list.c_str());
        if (load && (h2 & 0x8000))
            w.out.kind = rn == 13 ? Disassembled::kReturn : Disassembled::kBranch;
        return;
    }
    if (p || back) // LDRD, STRD
    {
        uint32_t imm = (h2 & 0xFF) * 4;
        std::string at;
        std::string offset = u ? number(imm) : imm ? number(-(int64_t)imm) : "#-0x0";
        if (!p)
            at = std::string("[") + kReg[rn] + "], " + offset;
        else if (back)
            at = std::string("[") + kReg[rn] + ", " + offset + "]!";
        else
            at = memory(rn, imm, u);
        w.op(load ? "ldrd" : "strd", "", "%s, %s, %s", kReg[rt], kReg[rd], at.c_str());
        if (rn == 15)
            w.literal(((w.pc + 4) & ~3u) + (u ? imm : 0u - imm));
        return;
    }
    if (!u)
    {
        std::string at = memory(rn, (h2 & 0xFF) * 4);
        if (load)
            w.op("ldrex", "", "%s, %s", kReg[rt], at.c_str());
        else
            w.op("strex", "", "%s, %s, %s", kReg[rd], kReg[rt], at.c_str());
        return;
    }
    uint32_t o = bits(h2, 7, 4);
    if (load && o < 2)
    {
        w.op(o ? "tbh" : "tbb", "", o ? "[%s, %s, lsl #1]" : "[%s, %s]", kReg[rn], kReg[rm]);
        w.out.kind = Disassembled::kBranch;
    }
    else if (o == 4 || o == 5)
    {
        if (load)
            w.op(o == 4 ? "ldrexb" : "ldrexh", "", "%s, [%s]", kReg[rt], kReg[rn]);
        else
            w.op(o == 4 ? "strexb" : "strexh", "", "%s, %s, [%s]", kReg[rm], kReg[rt], kReg[rn]);
    }
}

void wide(Writer& w, uint32_t h1, uint32_t h2)
{
    uint32_t group = bits(h1, 12, 11);
    if (group == 1)
    {
        if (h1 & 0x400)
        {
            if ((h2 & 0xE00) == 0xA00 && !(h1 & 0x1000) && (h1 & 0x300) != 0x300)
                vfp(w, h1, h2);
        }
        else if (h1 & 0x200)
        {
            uint32_t o = bits(h1, 8, 5), rd = bits(h2, 11, 8), rn = h1 & 15, rm = h2 & 15;
            uint32_t type = bits(h2, 5, 4), amount = bits(h2, 14, 12) << 2 | bits(h2, 7, 6);
            if (o == 6)
            {
                if (!(h1 & 0x10) && !(h2 & 0x10))
                    w.op(h2 & 0x20 ? "pkhtb" : "pkhbt", "", "%s, %s, %s%s", kReg[rd], kReg[rn], kReg[rm],
                         shifted(h2 & 0x20 ? 2 : 0, amount).c_str());
                return;
            }
            dataProcessing(w, o, h1 & 0x10, rd, rn, kReg[rm] + shifted(type, amount), false);
        }
        else
            multipleAndExclusive(w, h1, h2);
    }
    else if (group == 2)
    {
        if (h2 & 0x8000)
            branchesAndSystem(w, h1, h2);
        else if (h1 & 0x200)
            plainImmediate(w, h1, h2);
        else
        {
            uint32_t imm12 = (h1 >> 10 & 1) << 11 | bits(h2, 14, 12) << 8 | (h2 & 0xFF);
            dataProcessing(w, bits(h1, 8, 5), h1 & 0x10, bits(h2, 11, 8), h1 & 15, number(expandImm(imm12)), true);
        }
    }
    else if (!(h1 & 0x400))
    {
        if (h1 & 0x200)
            multiplyAndMore(w, h1, h2);
        else
            loadStore(w, h1, h2);
    }
}
} // namespace

Disassembled disassemble(uint32_t pc, uint16_t h1, uint16_t h2, uint8_t& it)
{
    Writer w;
    w.pc = pc;
    if (it)
    {
        w.inIt = true;
        w.cond = kCond[it >> 4];
        it = (it & 7) ? (uint8_t)((it & 0xE0) | (it << 1 & 0x1F)) : 0;
    }
    bool isWide = isWideInstruction(h1);
    w.out.length = isWide ? 4 : 2;
    isWide ? wide(w, h1, h2) : narrow(w, h1, it);
    if (!w.out.known)
    {
        w.out = {};
        w.out.length = isWide ? 4 : 2;
        char t[32];
        if (isWide)
            snprintf(t, sizeof(t), ".inst.w\t0x%04x%04x", h1, h2);
        else
            snprintf(t, sizeof(t), ".inst.n\t0x%04x", h1);
        w.out.text = t;
    }
    return w.out;
}
