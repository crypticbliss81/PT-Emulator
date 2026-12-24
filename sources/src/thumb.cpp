// Thumb-2 decoder and instruction handlers for the Cortex-M4F.
// Instructions are decoded once into an Op; PC-relative operands are resolved
// to absolute values at that point.
#include "cpu.h"
#include "fpu.h"

#include <bit>

#define OP(name) static inline void name(Cpu& c, const Op& o)

// Stands in for everything that has not been decoded yet.
void decodeAndRun(Cpu& c, const Op&, uint32_t pc)
{
    const Op& op = c.fetch(pc);
    c.npc = pc + op.len;
    [[clang::musttail]] return op.run()(c, op, pc);
}

// Stands in for an instruction with a breakpoint.
static void runBreakpoint(Cpu& c, const Op& op, uint32_t pc)
{
    if (!c.stopAtBreakpoint(pc))
        c.runDecoded(pc, op);
}
int32_t breakpointHandler() { return (int32_t)((intptr_t)&runBreakpoint - (intptr_t)&decodeAndRun); }

static inline bool conditionHolds(const Cpu& c, uint32_t cond)
{
    bool n = c.flagN >> 31, z = c.flagZ == 0, cf = c.flagC, v = c.flagV;
    bool result;
    switch (cond >> 1)
    {
        case 0: result = z; break;
        case 1: result = cf; break;
        case 2: result = n; break;
        case 3: result = v; break;
        case 4: result = cf && !z; break;
        case 5: result = n == v; break;
        case 6: result = n == v && !z; break;
        default: return true;
    }
    return result != (bool)(cond & 1);
}
bool condition(const Cpu& c, uint32_t cond) { return conditionHolds(c, cond); }

namespace
{
enum ShiftType
{
    kLsl,
    kLsr,
    kAsr,
    kRor,
    kRrx
};

inline void setNZ(Cpu& c, uint32_t v)
{
    c.flagN = v;
    c.flagZ = v;
}

inline uint32_t addCarry(Cpu& c, uint32_t a, uint32_t b, uint32_t carry, bool flags)
{
    uint64_t wide = (uint64_t)a + b + carry;
    uint32_t res = (uint32_t)wide;
    if (flags)
    {
        setNZ(c, res);
        c.flagC = (uint32_t)(wide >> 32);
        c.flagV = ((a ^ res) & (b ^ res)) >> 31;
    }
    return res;
}

// Shift by a constant as encoded in the instruction (amount already decoded).
inline uint32_t shiftImm(uint32_t v, int type, uint32_t n, uint32_t carryIn, uint32_t& carry)
{
    switch (type)
    {
        case kLsl:
            if (n == 0)
            {
                carry = carryIn;
                return v;
            }
            carry = (v >> (32 - n)) & 1;
            return v << n;
        case kLsr: carry = (v >> (n - 1)) & 1; return n >= 32 ? 0 : v >> n;
        case kAsr: carry = ((int32_t)v >> (n >= 32 ? 31 : n - 1)) & 1; return (int32_t)v >> (n >= 32 ? 31 : n);
        case kRor: carry = (v >> (n - 1)) & 1; return std::rotr(v, (int)n);
        default: carry = v & 1; return (carryIn << 31) | (v >> 1);
    }
}

// Shift by a register value, 0..255.
inline uint32_t shiftReg(uint32_t v, int type, uint32_t n, uint32_t carryIn, uint32_t& carry)
{
    carry = carryIn;
    if (n == 0)
        return v;
    switch (type)
    {
        case kLsl:
            carry = n <= 32 ? (v >> (32 - n)) & 1 : 0;
            return n < 32 ? v << n : 0;
        case kLsr:
            carry = n <= 32 ? (v >> (n - 1)) & 1 : 0;
            return n < 32 ? v >> n : 0;
        case kAsr:
            if (n >= 32)
            {
                carry = v >> 31;
                return (int32_t)v >> 31;
            }
            carry = (v >> (n - 1)) & 1;
            return (int32_t)v >> n;
        default:
        {
            uint32_t res = std::rotr(v, (int)(n & 31));
            carry = res >> 31;
            return res;
        }
    }
}

inline int32_t satSigned(Cpu& c, int64_t v, int bits)
{
    int64_t hi = (1ll << (bits - 1)) - 1, lo = -(1ll << (bits - 1));
    if (v > hi)
    {
        c.flagQ = 1;
        return (int32_t)hi;
    }
    if (v < lo)
    {
        c.flagQ = 1;
        return (int32_t)lo;
    }
    return (int32_t)v;
}

inline uint32_t satUnsigned(Cpu& c, int64_t v, int bits)
{
    int64_t hi = (1ll << bits) - 1;
    if (v > hi)
    {
        c.flagQ = 1;
        return (uint32_t)hi;
    }
    if (v < 0)
    {
        c.flagQ = 1;
        return 0;
    }
    return (uint32_t)v;
}

//---------------------------------------------------------------- data processing

enum Alu
{
    kAnd,
    kBic,
    kOrr,
    kOrn,
    kEor,
    kAdd,
    kAdc,
    kSbc,
    kSub,
    kRsb,
    kMov,
    kMvn,
    kTst,
    kTeq,
    kCmn,
    kCmp
};

template<Alu A>
inline void aluRun(Cpu& c, const Op& o, uint32_t b, uint32_t carry)
{
    uint32_t a = (A == kMov || A == kMvn) ? 0 : c.r[o.rn];
    bool flags = o.s & c.sMask;
    uint32_t res;
    if constexpr (A == kAdd || A == kCmn)
        res = addCarry(c, a, b, 0, flags);
    else if constexpr (A == kAdc)
        res = addCarry(c, a, b, c.flagC, flags);
    else if constexpr (A == kSbc)
        res = addCarry(c, a, ~b, c.flagC, flags);
    else if constexpr (A == kSub || A == kCmp)
        res = addCarry(c, a, ~b, 1, flags);
    else if constexpr (A == kRsb)
        res = addCarry(c, ~a, b, 1, flags);
    else
    {
        if constexpr (A == kAnd || A == kTst)
            res = a & b;
        else if constexpr (A == kBic)
            res = a & ~b;
        else if constexpr (A == kOrr)
            res = a | b;
        else if constexpr (A == kOrn)
            res = a | ~b;
        else if constexpr (A == kEor || A == kTeq)
            res = a ^ b;
        else if constexpr (A == kMov)
            res = b;
        else
            res = ~b;
        if (flags)
        {
            setNZ(c, res);
            c.flagC = carry;
        }
    }
    if constexpr (A != kTst && A != kTeq && A != kCmn && A != kCmp)
        c.r[o.rd] = res;
}

// aux: 0 keeps the carry flag, 1 clears it, 2 sets it.
template<Alu A>
OP(aluImm)
{
    aluRun<A>(c, o, o.imm, o.aux == 0 ? c.flagC : o.aux - 1u);
}

template<Alu A>
OP(aluReg)
{
    aluRun<A>(c, o, c.r[o.rm], c.flagC);
}

template<Alu A>
OP(aluShift)
{
    uint32_t carry;
    uint32_t b = shiftImm(c.r[o.rm], o.aux, o.sh, c.flagC, carry);
    aluRun<A>(c, o, b, carry);
}

using Fn = StepFn;

// Runs a handler and jumps straight on to the next instruction. The main loop
// only gets control back at the deadline. Handlers that never write npc go to
// the neighbouring op, which saves a chain of dependent loads.
template<Fn F, bool JUMPS>
void threaded(Cpu& c, const Op& o, uint32_t pc)
{
    F(c, o);
    if (c.cycles >= c.deadline) [[unlikely]]
        return;
    const Op* next;
    if constexpr (JUMPS)
    {
        pc = c.npc;
        next = &c.codeMap[pc >> 16][(pc & 0xFFFF) >> 1];
    }
    else
    {
#ifdef PTEMU_CHECK
        if (c.npc != pc + o.len)
            __builtin_trap();
#endif
        pc += o.len;
        next = &o + (o.len >> 1);
    }
    c.r[15] = pc + 4;
    c.npc = pc + next->len;
    c.cycles++;
    c.instructions++;
    [[clang::musttail]] return next->run()(c, *next, pc);
}

struct Entry
{
    StepFn step;
    Op::RunFn run, runJump;
};
template<Fn F>
inline constexpr Entry entry = { F, threaded<F, false>, threaded<F, true> };
using Handler = const Entry*;

struct Decoded : Op
{
    Handler fn = nullptr;
    bool jumps = false; // the instruction may write the program counter
    StepFn finish(Op& out)
    {
        handler = (int32_t)((intptr_t)(jumps ? fn->runJump : fn->run) - (intptr_t)&decodeAndRun);
        out = *this;
        return fn->step;
    }
};
#define ALU_TABLE(F)                                                                           \
    {                                                                                          \
        &entry<F<kAnd>>, &entry<F<kBic>>, &entry<F<kOrr>>, &entry<F<kOrn>>, &entry<F<kEor>>,   \
          &entry<F<kAdd>>, &entry<F<kAdc>>, &entry<F<kSbc>>, &entry<F<kSub>>,                  \
          &entry<F<kRsb>>, &entry<F<kMov>>, &entry<F<kMvn>>, &entry<F<kTst>>,                  \
          &entry<F<kTeq>>, &entry<F<kCmn>>, &entry<F<kCmp>>                                    \
    }
const Handler kAluImm[] = ALU_TABLE(aluImm);
const Handler kAluReg[] = ALU_TABLE(aluReg);
const Handler kAluShift[] = ALU_TABLE(aluShift);

OP(shiftByReg)
{
    uint32_t carry;
    uint32_t res = shiftReg(c.r[o.rn], o.aux, c.r[o.rm] & 0xFF, c.flagC, carry);
    if (o.s & c.sMask)
    {
        setNZ(c, res);
        c.flagC = carry;
    }
    c.r[o.rd] = res;
}

OP(addHi)
{
    c.r[o.rd] += c.r[o.rm];
    if (o.rd == 13)
        c.r[13] &= ~3u;
}
OP(addPc)
{
    c.npc = (c.r[15] + c.r[o.rm]) & ~1u;
    c.cycles += 2;
}
OP(movReg) { c.r[o.rd] = c.r[o.rm]; }
OP(movSp) { c.r[13] = c.r[o.rm] & ~3u; }
OP(movPc)
{
    c.npc = c.r[o.rm] & ~1u;
    c.cycles += 2;
}
OP(movImm) { c.r[o.rd] = o.imm; }
OP(movt) { c.r[o.rd] = (c.r[o.rd] & 0xFFFF) | o.imm; }
OP(addWide) { c.r[o.rd] = c.r[o.rn] + o.imm; }
static void nop(Cpu&, const Op&) {}

//---------------------------------------------------------------- branches

OP(branch)
{
    c.npc = o.imm;
    c.cycles += 1;
}
OP(branchCond)
{
    if (conditionHolds(c, o.aux))
    {
        c.npc = o.imm;
        c.cycles += 1;
    }
}
OP(branchLink)
{
    c.r[14] = c.npc | 1;
    c.npc = o.imm;
    c.cycles += 1;
}
OP(bx)
{
    c.cycles += 2;
    c.branchTo(c.r[o.rm]);
}
OP(blx)
{
    uint32_t target = c.r[o.rm];
    c.r[14] = c.npc | 1;
    c.cycles += 2;
    c.branchTo(target);
}
OP(cbz)
{
    if ((c.r[o.rn] == 0) != (bool)o.aux)
    {
        c.npc = o.imm;
        c.cycles += 1;
    }
}
OP(tableBranch)
{
    uint32_t off = o.aux ? c.read<uint16_t>(c.r[o.rn] + c.r[o.rm] * 2)
                         : c.read<uint8_t>(c.r[o.rn] + c.r[o.rm]);
    c.npc = c.r[15] + off * 2;
    c.cycles += 3;
}
OP(itBlock) { c.itstate = o.imm; }
// The main loop takes the instructions of an IT block one by one.
void runItBlock(Cpu& c, const Op& o, uint32_t) { itBlock(c, o); }
template<>
inline constexpr Entry entry<itBlock> = { itBlock, runItBlock, runItBlock };

//---------------------------------------------------------------- system

static void svc(Cpu& c, const Op&)
{
    if (c.groupPriority(c.prio[11]) < c.executionPriority())
        c.setPending(11, true);
    else
        c.fault("SVC that cannot interrupt", c.r[15] - 4, kBlockedSvc);
}
// aux: 1 for a coprocessor instruction
OP(undefined) { c.fault("undefined instruction", o.imm, o.aux ? kNoCoprocessor : kUndefinedCode); }
OP(unmappedCode)
{
    bool device = (o.imm >= 0x40000000 && o.imm < 0x60000000) || o.imm >= 0xA0000000;
    c.fault("code fetch from unmapped memory", o.imm, device ? kExecuteNever : kFetchError);
}
OP(bkpt) { c.fault("breakpoint", o.imm, kBreakpoint); }
static void wfi(Cpu& c, const Op&)
{
    c.sleeping = true;
    c.waitingForEvent = false;
    c.requestAttention();
}
static void wfe(Cpu& c, const Op&)
{
    c.sleeping = c.waitingForEvent = !c.eventSeen;
    c.eventSeen = false;
    c.requestAttention();
}
static void sev(Cpu& c, const Op&) { c.eventSeen = true; }
OP(cps)
{
    // aux bit 0: 1 disables. imm bit 0: F, bit 1: I
    if (o.imm & 2)
        c.primask = o.aux;
    if (o.imm & 1)
        c.faultmask = o.aux;
    if (!o.aux)
        c.requestAttention();
}
OP(mrs)
{
    uint32_t v = 0;
    switch (o.imm)
    {
        case 0:
        case 1:
        case 2:
        case 3: v = (c.xpsr() & 0xF80F0000) | ((o.imm & 1) ? c.ipsr : 0); break;
        case 5:
        case 7: v = c.ipsr; break;
        case 8: v = (c.control & 2) ? c.spOther : c.r[13]; break;
        case 9: v = (c.control & 2) ? c.r[13] : c.spOther; break;
        case 16: v = c.primask; break;
        case 17:
        case 18: v = c.basepri; break;
        case 19: v = c.faultmask; break;
        case 20: v = c.control; break;
        default: break;
    }
    c.r[o.rd] = v;
}
} // namespace

// Needs access to the stack switching of the core.
struct Exec
{
    OP(msr)
    {
        uint32_t v = c.r[o.rn];
        switch (o.imm)
        {
            case 0:
            case 1:
            case 2:
            case 3:
                if (o.aux & 2)
                    c.setApsr(v);
                if (o.aux & 1)
                    c.ge = (v >> 16) & 15;
                break;
            case 8: (c.usingPsp ? c.spOther : c.r[13]) = v & ~3u; break;
            case 9: (c.usingPsp ? c.r[13] : c.spOther) = v & ~3u; break;
            case 16: c.primask = v & 1; break;
            case 17: c.basepri = v & 0xF0; break;
            case 18:
                if ((v & 0xF0) && ((v & 0xF0) < c.basepri || !c.basepri))
                    c.basepri = v & 0xF0;
                break;
            case 19: c.faultmask = v & 1; break;
            case 20:
                if (c.ipsr == 0)
                {
                    c.control = v & 7;
                    c.swapStacks(v & 2);
                }
                else
                    c.control = (c.control & 2) | (v & 5);
                break;
            default: break;
        }
        c.requestAttention();
    }
};

namespace
{
//---------------------------------------------------------------- load and store

// Multiple, double and exclusive accesses have to be aligned in any case.
inline bool misaligned(Cpu& c, uint32_t addr, uint32_t size = 4)
{
    if (!(addr & (size - 1))) [[likely]]
        return false;
    c.fault("unaligned access", addr, kUnaligned);
    return true;
}
// The others only if the program asks for it (CCR.UNALIGN_TRP).
template<typename T>
inline bool trapsUnaligned(Cpu& c, uint32_t addr)
{
    return sizeof(T) > 1 && (addr & (sizeof(T) - 1)) && (c.ccr & 8) && misaligned(c, addr, sizeof(T));
}

template<typename T>
inline uint32_t load(Cpu& c, uint32_t addr)
{
    if (trapsUnaligned<T>(c, addr)) [[unlikely]]
        return 0; // the register gets its old value back
    c.cycles += 1;
    if constexpr (std::is_signed_v<T>)
        return (uint32_t)(int32_t)(T)c.read<std::make_unsigned_t<T>>(addr);
    else
        return c.read<T>(addr);
}
template<typename T>
inline void store(Cpu& c, uint32_t addr, uint32_t v)
{
    if (trapsUnaligned<T>(c, addr)) [[unlikely]]
        return;
    c.write<T>(addr, (T)v);
}
inline void setLoaded(Cpu& c, uint32_t rd, uint32_t v)
{
    if (rd == 15) [[unlikely]]
    {
        c.cycles += 2;
        c.branchTo(v);
        return;
    }
    c.r[rd] = v;
}
template<typename T>
inline void loadTo(Cpu& c, uint32_t rd, uint32_t addr)
{
    setLoaded(c, rd, load<T>(c, addr));
}

// Offset addressing
template<typename T>
OP(ldrImm)
{
    loadTo<T>(c, o.rd, c.r[o.rn] + o.imm);
}
template<typename T>
OP(ldrLit)
{
    loadTo<T>(c, o.rd, o.imm);
}
template<typename T>
OP(ldrReg)
{
    loadTo<T>(c, o.rd, c.r[o.rn] + (c.r[o.rm] << o.sh));
}
template<typename T>
OP(ldrPre)
{
    uint32_t a = c.r[o.rn] + o.imm, v = load<T>(c, a);
    c.r[o.rn] = a;
    setLoaded(c, o.rd, v);
}
template<typename T>
OP(ldrPost)
{
    uint32_t a = c.r[o.rn], v = load<T>(c, a);
    c.r[o.rn] = a + o.imm;
    setLoaded(c, o.rd, v);
}
template<typename T>
OP(strImm)
{
    store<T>(c, c.r[o.rn] + o.imm, c.r[o.rd]);
}
template<typename T>
OP(strReg)
{
    store<T>(c, c.r[o.rn] + (c.r[o.rm] << o.sh), c.r[o.rd]);
}
template<typename T>
OP(strPre)
{
    uint32_t a = c.r[o.rn] + o.imm;
    uint32_t v = c.r[o.rd];
    store<T>(c, a, v);
    c.r[o.rn] = a;
}
template<typename T>
OP(strPost)
{
    uint32_t a = c.r[o.rn];
    store<T>(c, a, c.r[o.rd]);
    c.r[o.rn] = a + o.imm;
}

// imm: register list, aux: write back, sh: 1 for decrement before
OP(ldm)
{
    uint32_t list = o.imm, n = std::popcount(list);
    uint32_t a = c.r[o.rn];
    uint32_t end = o.sh ? a - n * 4 : a + n * 4;
    if (o.sh)
        a = end;
    if (misaligned(c, a)) [[unlikely]]
        return;
    c.cycles += n;
    while (list)
    {
        int i = std::countr_zero(list);
        list &= list - 1;
        uint32_t v = c.read<uint32_t>(a);
        a += 4;
        if (i == 15)
        {
            if (o.aux)
                c.r[o.rn] = end;
            c.cycles += 2;
            c.branchTo(v);
            return;
        }
        c.r[i] = v;
    }
    if (o.aux)
        c.r[o.rn] = end;
}
OP(stm)
{
    uint32_t list = o.imm, n = std::popcount(list);
    uint32_t a = c.r[o.rn];
    uint32_t end = o.sh ? a - n * 4 : a + n * 4;
    if (o.sh)
        a = end;
    if (misaligned(c, a)) [[unlikely]]
        return;
    c.cycles += n;
    while (list)
    {
        int i = std::countr_zero(list);
        list &= list - 1;
        c.write<uint32_t>(a, c.r[i]);
        a += 4;
    }
    if (o.aux)
        c.r[o.rn] = end;
}

// aux bit 0: index before access, bit 1: write back. ra is the second register.
OP(ldrd)
{
    uint32_t base = o.rn == 15 ? c.r[15] & ~3u : c.r[o.rn];
    uint32_t a = (o.aux & 1) ? base + o.imm : base;
    if (misaligned(c, a)) [[unlikely]]
        return;
    uint32_t lo = c.read<uint32_t>(a), hi = c.read<uint32_t>(a + 4);
    if (o.aux & 2)
        c.r[o.rn] = base + o.imm;
    c.r[o.rd] = lo;
    c.r[o.ra] = hi;
    c.cycles += 2;
}
OP(strd)
{
    uint32_t base = c.r[o.rn];
    uint32_t a = (o.aux & 1) ? base + o.imm : base;
    if (misaligned(c, a)) [[unlikely]]
        return;
    c.write<uint32_t>(a, c.r[o.rd]);
    c.write<uint32_t>(a + 4, c.r[o.ra]);
    if (o.aux & 2)
        c.r[o.rn] = base + o.imm;
    c.cycles += 2;
}

template<typename T>
OP(ldrex)
{
    if (misaligned(c, c.r[o.rn] + o.imm, sizeof(T))) [[unlikely]]
        return;
    c.exclusive = true;
    loadTo<T>(c, o.rd, c.r[o.rn] + o.imm);
}
template<typename T>
OP(strex)
{
    if (misaligned(c, c.r[o.rn] + o.imm, sizeof(T))) [[unlikely]]
        return;
    if (c.exclusive)
    {
        c.write<T>(c.r[o.rn] + o.imm, (T)c.r[o.ra]);
        c.r[o.rd] = 0;
    }
    else
        c.r[o.rd] = 1;
    c.exclusive = false;
    c.cycles += 1;
}
static void clrex(Cpu& c, const Op&) { c.exclusive = false; }

//---------------------------------------------------------------- multiply, divide, saturate

OP(mul)
{
    uint32_t res = c.r[o.rn] * c.r[o.rm];
    if (o.s & c.sMask)
        setNZ(c, res);
    c.r[o.rd] = res;
}
OP(mla) { c.r[o.rd] = c.r[o.rn] * c.r[o.rm] + c.r[o.ra]; }
OP(mls) { c.r[o.rd] = c.r[o.ra] - c.r[o.rn] * c.r[o.rm]; }

inline int64_t half(uint32_t v, bool top) { return (int16_t)(top ? v >> 16 : v); }

inline uint32_t accumulate(Cpu& c, int64_t v, uint32_t ra)
{
    int64_t sum = v + (ra == 15 ? 0 : (int64_t)(int32_t)c.r[ra]);
    if (sum != (int32_t)sum)
        c.flagQ = 1;
    return (uint32_t)sum;
}

// aux bit 1: top half of Rn, bit 0: top half of Rm
OP(smlaxy)
{
    c.r[o.rd] =
      accumulate(c, half(c.r[o.rn], o.aux & 2) * half(c.r[o.rm], o.aux & 1), o.ra);
}
OP(smlaw)
{
    int64_t p = ((int64_t)(int32_t)c.r[o.rn] * half(c.r[o.rm], o.aux & 1)) >> 16;
    c.r[o.rd] = accumulate(c, p, o.ra);
}
// aux bit 0: exchange the halves of Rm, bit 1: subtract
OP(smlad)
{
    uint32_t n = c.r[o.rn], m = c.r[o.rm];
    if (o.aux & 1)
        m = std::rotr(m, 16);
    int64_t p1 = half(n, false) * half(m, false), p2 = half(n, true) * half(m, true);
    c.r[o.rd] = accumulate(c, (o.aux & 2) ? p1 - p2 : p1 + p2, o.ra);
}
// aux bit 0: round, bit 1: subtract
OP(smmla)
{
    int64_t p = (int64_t)(int32_t)c.r[o.rn] * (int32_t)c.r[o.rm];
    uint64_t acc = o.ra == 15 ? 0 : (uint64_t)c.r[o.ra] << 32;
    uint64_t res = (o.aux & 2) ? acc - (uint64_t)p : acc + (uint64_t)p;
    if (o.aux & 1)
        res += 0x80000000u;
    c.r[o.rd] = (uint32_t)(res >> 32);
}
inline uint32_t byteAt(uint32_t v, int i) { return (v >> (i * 8)) & 0xFF; }
OP(usad8)
{
    uint32_t sum = o.ra == 15 ? 0 : c.r[o.ra];
    for (int i = 0; i < 4; i++)
    {
        int d = (int)byteAt(c.r[o.rn], i) - (int)byteAt(c.r[o.rm], i);
        sum += d < 0 ? -d : d;
    }
    c.r[o.rd] = sum;
}

// Long multiplies: rd is the low word, ra the high word.
inline void putLong(Cpu& c, const Op& o, uint64_t v)
{
    c.r[o.rd] = (uint32_t)v;
    c.r[o.ra] = (uint32_t)(v >> 32);
}
inline uint64_t getLong(Cpu& c, const Op& o) { return ((uint64_t)c.r[o.ra] << 32) | c.r[o.rd]; }
OP(smull) { putLong(c, o, (int64_t)(int32_t)c.r[o.rn] * (int32_t)c.r[o.rm]); }
OP(umull) { putLong(c, o, (uint64_t)c.r[o.rn] * c.r[o.rm]); }
OP(smlal) { putLong(c, o, getLong(c, o) + (uint64_t)((int64_t)(int32_t)c.r[o.rn] * (int32_t)c.r[o.rm])); }
OP(umlal) { putLong(c, o, getLong(c, o) + (uint64_t)c.r[o.rn] * c.r[o.rm]); }
OP(umaal) { putLong(c, o, (uint64_t)c.r[o.rn] * c.r[o.rm] + c.r[o.ra] + c.r[o.rd]); }
OP(smlalxy)
{
    putLong(c, o, getLong(c, o) + (uint64_t)(half(c.r[o.rn], o.aux & 2) * half(c.r[o.rm], o.aux & 1)));
}
OP(smlald)
{
    uint32_t n = c.r[o.rn], m = c.r[o.rm];
    if (o.aux & 1)
        m = std::rotr(m, 16);
    int64_t p1 = half(n, false) * half(m, false), p2 = half(n, true) * half(m, true);
    putLong(c, o, getLong(c, o) + (uint64_t)((o.aux & 2) ? p1 - p2 : p1 + p2));
}
inline bool dividesByZero(Cpu& c, uint32_t divisor)
{
    if (divisor || !(c.ccr & 16)) [[likely]]
        return false;
    c.fault("division by zero", c.r[15] - 4, kDivideByZeroTrap);
    return true;
}
OP(sdiv)
{
    if (dividesByZero(c, c.r[o.rm])) [[unlikely]]
        return;
    int32_t n = c.r[o.rn], m = c.r[o.rm];
    c.r[o.rd] = m == 0 ? 0 : (n == INT32_MIN && m == -1) ? (uint32_t)n : (uint32_t)(n / m);
    c.cycles += 6;
}
OP(udiv)
{
    if (dividesByZero(c, c.r[o.rm])) [[unlikely]]
        return;
    uint32_t m = c.r[o.rm];
    c.r[o.rd] = m ? c.r[o.rn] / m : 0;
    c.cycles += 6;
}

// imm: saturation width, aux/sh: shift of the operand
OP(ssat)
{
    uint32_t unused;
    int32_t v = (int32_t)shiftImm(c.r[o.rn], o.aux, o.sh, 0, unused);
    c.r[o.rd] = (uint32_t)satSigned(c, v, o.imm);
}
OP(usat)
{
    uint32_t unused;
    int32_t v = (int32_t)shiftImm(c.r[o.rn], o.aux, o.sh, 0, unused);
    c.r[o.rd] = satUnsigned(c, v, o.imm);
}
OP(ssat16)
{
    uint32_t v = c.r[o.rn];
    uint32_t lo = satSigned(c, (int16_t)v, o.imm), hi = satSigned(c, (int16_t)(v >> 16), o.imm);
    c.r[o.rd] = (lo & 0xFFFF) | (hi << 16);
}
OP(usat16)
{
    uint32_t v = c.r[o.rn];
    uint32_t lo = satUnsigned(c, (int16_t)v, o.imm), hi = satUnsigned(c, (int16_t)(v >> 16), o.imm);
    c.r[o.rd] = lo | (hi << 16);
}
// aux bit 0: subtract, bit 1: double Rn first
OP(qadd)
{
    int64_t m = (int32_t)c.r[o.rm], n = (int32_t)c.r[o.rn];
    if (o.aux & 2)
        n = satSigned(c, n * 2, 32);
    c.r[o.rd] = (uint32_t)satSigned(c, (o.aux & 1) ? m - n : m + n, 32);
}

//---------------------------------------------------------------- bit fields, extension, packing

OP(bfi)
{
    uint32_t mask = o.imm << o.sh;
    uint32_t src = o.rn == 15 ? 0 : c.r[o.rn] << o.sh;
    c.r[o.rd] = (c.r[o.rd] & ~mask) | (src & mask);
}
OP(ubfx) { c.r[o.rd] = (c.r[o.rn] >> o.sh) & o.imm; }
OP(sbfx) { c.r[o.rd] = (uint32_t)((int32_t)(c.r[o.rn] << o.aux) >> o.sh); }

template<int KIND> // 0 sxth, 1 uxth, 2 sxtb16, 3 uxtb16, 4 sxtb, 5 uxtb
OP(extend)
{
    uint32_t v = std::rotr(c.r[o.rm], o.sh);
    uint32_t base = o.rn == 15 ? 0 : c.r[o.rn];
    if constexpr (KIND == 0)
        v = base + (uint32_t)(int32_t)(int16_t)v;
    else if constexpr (KIND == 1)
        v = base + (uint16_t)v;
    else if constexpr (KIND == 4)
        v = base + (uint32_t)(int32_t)(int8_t)v;
    else if constexpr (KIND == 5)
        v = base + (uint8_t)v;
    else
    {
        uint32_t lo = KIND == 2 ? (uint32_t)(int8_t)v : (uint8_t)v;
        uint32_t hi = KIND == 2 ? (uint32_t)(int8_t)(v >> 16) : (uint8_t)(v >> 16);
        v = ((base + lo) & 0xFFFF) | (((base >> 16) + hi) << 16);
    }
    c.r[o.rd] = v;
}
const Handler kExtend[] = { &entry<extend<0>>, &entry<extend<1>>, &entry<extend<2>>,
                            &entry<extend<3>>, &entry<extend<4>>, &entry<extend<5>> };

OP(rev) { c.r[o.rd] = std::byteswap(c.r[o.rm]); }
OP(rev16) { c.r[o.rd] = std::rotr(std::byteswap(c.r[o.rm]), 16); }
OP(revsh) { c.r[o.rd] = (uint32_t)(int32_t)(int16_t)std::byteswap((uint16_t)c.r[o.rm]); }
OP(rbit)
{
    uint32_t v = std::byteswap(c.r[o.rm]);
    v = ((v >> 4) & 0x0F0F0F0F) | ((v & 0x0F0F0F0F) << 4);
    v = ((v >> 2) & 0x33333333) | ((v & 0x33333333) << 2);
    c.r[o.rd] = ((v >> 1) & 0x55555555) | ((v & 0x55555555) << 1);
}
OP(clz) { c.r[o.rd] = std::countl_zero(c.r[o.rm]); }
// aux: shift type; ra: 1 for PKHTB
OP(pkh)
{
    uint32_t unused;
    uint32_t m = shiftImm(c.r[o.rm], o.aux, o.sh, 0, unused);
    c.r[o.rd] = o.ra ? (c.r[o.rn] & 0xFFFF0000) | (m & 0xFFFF) : (c.r[o.rn] & 0xFFFF) | (m & 0xFFFF0000);
}
OP(sel)
{
    uint32_t mask = 0;
    for (int i = 0; i < 4; i++)
        mask |= (c.ge >> i) & 1 ? 0xFFu << (i * 8) : 0;
    c.r[o.rd] = (c.r[o.rn] & mask) | (c.r[o.rm] & ~mask);
}

// Parallel add and subtract. imm: operation (op1), aux: prefix (op2).
OP(parallel)
{
    uint32_t n = c.r[o.rn], m = c.r[o.rm];
    bool isUnsigned = o.aux & 4;
    int mode = o.aux & 3; // 0 plain, 1 saturating, 2 halving
    uint32_t res = 0, ge = 0;
    uint32_t savedQ = c.flagQ; // these never touch Q

    auto finish = [&](int v, int bits, bool sub) -> uint32_t {
        uint32_t mask = (1u << bits) - 1;
        if (mode == 1)
            v = isUnsigned ? (int)satUnsigned(c, v, bits) : satSigned(c, v, bits);
        else if (mode == 2)
            v >>= 1;
        (void)sub;
        return (uint32_t)v & mask;
    };
    auto geBit = [&](int v, int bits, bool sub) {
        return isUnsigned && !sub ? v >= (1 << bits) : v >= 0;
    };

    if (o.imm == 0 || o.imm == 4) // add8, sub8
    {
        bool sub = o.imm == 4;
        for (int i = 0; i < 4; i++)
        {
            int a = isUnsigned ? (int)byteAt(n, i) : (int8_t)byteAt(n, i);
            int b = isUnsigned ? (int)byteAt(m, i) : (int8_t)byteAt(m, i);
            int v = sub ? a - b : a + b;
            res |= finish(v, 8, sub) << (i * 8);
            ge |= geBit(v, 8, sub) ? 1u << i : 0;
        }
    }
    else
    {
        int nl = isUnsigned ? (int)(uint16_t)n : (int16_t)n;
        int nh = isUnsigned ? (int)(n >> 16) : (int16_t)(n >> 16);
        int ml = isUnsigned ? (int)(uint16_t)m : (int16_t)m;
        int mh = isUnsigned ? (int)(m >> 16) : (int16_t)(m >> 16);
        bool subLo, subHi;
        switch (o.imm)
        {
            case 1: subLo = subHi = false; break;                          // add16
            case 2: subLo = true, subHi = false; std::swap(ml, mh); break; // asx
            case 6: subLo = false, subHi = true; std::swap(ml, mh); break; // sax
            default: subLo = subHi = true; break;                          // sub16
        }
        int lo = subLo ? nl - ml : nl + ml, hi = subHi ? nh - mh : nh + mh;
        res = finish(lo, 16, subLo) | (finish(hi, 16, subHi) << 16);
        ge = (geBit(lo, 16, subLo) ? 3 : 0) | (geBit(hi, 16, subHi) ? 12 : 0);
    }
    c.flagQ = savedQ;
    if (mode == 0)
        c.ge = ge;
    c.r[o.rd] = res;
}

//---------------------------------------------------------------- floating point

#define FOP(name)                                                                              \
    static void name##Body(Cpu& c, const Op& o);                                               \
    OP(name)                                                                                   \
    {                                                                                          \
        if (!c.fpuReady && !c.prepareFpu()) [[unlikely]]                                       \
            return;                                                                            \
        name##Body(c, o);                                                                      \
    }                                                                                          \
    static void name##Body(Cpu& c, const Op& o)

// The FPU of the PC does the everyday work. Written as assembly, so that the
// compiler neither drops nor invents an operation: the exception flags collect
// in the MXCSR. The software version takes over where the two disagree.
#define HOST_OP(name, instruction)                                                             \
    inline uint32_t name(uint32_t a, uint32_t b)                                               \
    {                                                                                          \
        float x = std::bit_cast<float>(a), y = std::bit_cast<float>(b);                        \
        asm volatile(instruction " %1, %0" : "+x"(x) : "x"(y));                                \
        return std::bit_cast<uint32_t>(x);                                                     \
    }
HOST_OP(hostAdd, "addss")
HOST_OP(hostMul, "mulss")
HOST_OP(hostDiv, "divss")
HOST_OP(hostSqrt, "sqrtss")

const bool kHostHasFma = __builtin_cpu_supports("fma");
inline uint32_t hostFma(uint32_t addend, uint32_t a, uint32_t b)
{
    float x = std::bit_cast<float>(addend), y = std::bit_cast<float>(a), z = std::bit_cast<float>(b);
    asm volatile("vfmadd231ss %2, %1, %0" : "+x"(x) : "x"(y), "x"(z));
    return std::bit_cast<uint32_t>(x);
}

inline bool special(const Cpu& c) { return c.fpscr & fpu::kSpecialModes; }
// ARM looks for tiny results before rounding, the PC afterwards. That only
// makes a difference for the smallest normal number.
inline bool suspicious(uint32_t v) { return fpu::isNan(v) || (v & 0x7FFFFFFF) == 0x00800000; }

constexpr uint32_t kSignBit = 0x80000000;

inline uint32_t fpAdd(Cpu& c, uint32_t a, uint32_t b)
{
    if (!special(c)) [[likely]]
        if (uint32_t v = hostAdd(a, b); !fpu::isNan(v)) [[likely]]
            return v;
    return fpu::add(a, b, c.fpscr);
}
inline uint32_t fpSub(Cpu& c, uint32_t a, uint32_t b)
{
    // A NaN keeps its sign here, unlike with VNMLA and the like.
    return fpAdd(c, a, fpu::isNan(b) ? b : b ^ kSignBit);
}
inline uint32_t fpMul(Cpu& c, uint32_t a, uint32_t b)
{
    if (!special(c)) [[likely]]
        if (uint32_t v = hostMul(a, b); !suspicious(v)) [[likely]]
            return v;
    return fpu::mul(a, b, c.fpscr);
}
inline uint32_t fpFma(Cpu& c, uint32_t addend, uint32_t a, uint32_t b)
{
    if (!special(c) && kHostHasFma) [[likely]]
        if (uint32_t v = hostFma(addend, a, b); !suspicious(v)) [[likely]]
            return v;
    return fpu::mulAdd(addend, a, b, c.fpscr);
}

FOP(vadd) { c.s[o.rd] = fpAdd(c, c.s[o.rn], c.s[o.rm]); }
FOP(vsub) { c.s[o.rd] = fpSub(c, c.s[o.rn], c.s[o.rm]); }
FOP(vmul) { c.s[o.rd] = fpMul(c, c.s[o.rn], c.s[o.rm]); }
FOP(vnmul) { c.s[o.rd] = fpMul(c, c.s[o.rn], c.s[o.rm]) ^ kSignBit; }
FOP(vdiv)
{
    c.cycles += 13;
    uint32_t a = c.s[o.rn], b = c.s[o.rm];
    if (!special(c)) [[likely]]
        if (uint32_t v = hostDiv(a, b); !suspicious(v)) [[likely]]
        {
            c.s[o.rd] = v;
            return;
        }
    c.s[o.rd] = fpu::div(a, b, c.fpscr);
}
// aux bit 0: negate the product, bit 1: negate the accumulator
FOP(vmla)
{
    uint32_t product = fpMul(c, c.s[o.rn], c.s[o.rm]); // rounded first
    uint32_t p = (o.aux & 1) ? product ^ kSignBit : product;
    uint32_t a = (o.aux & 2) ? c.s[o.rd] ^ kSignBit : c.s[o.rd];
    c.s[o.rd] = fpAdd(c, a, p);
    c.cycles += 2;
}
FOP(vfma)
{
    uint32_t n = (o.aux & 1) ? c.s[o.rn] ^ kSignBit : c.s[o.rn];
    uint32_t a = (o.aux & 2) ? c.s[o.rd] ^ kSignBit : c.s[o.rd];
    c.s[o.rd] = fpFma(c, a, n, c.s[o.rm]);
    c.cycles += 2;
}
FOP(vmovReg) { c.s[o.rd] = c.s[o.rm]; }
FOP(vmovImm) { c.s[o.rd] = o.imm; }
FOP(vabs) { c.s[o.rd] = c.s[o.rm] & 0x7FFFFFFF; }
FOP(vneg) { c.s[o.rd] = c.s[o.rm] ^ kSignBit; }
FOP(vsqrt)
{
    c.cycles += 13;
    uint32_t a = c.s[o.rm];
    if (!special(c)) [[likely]]
        if (uint32_t v = hostSqrt(a, a); !fpu::isNan(v)) [[likely]]
        {
            c.s[o.rd] = v;
            return;
        }
    c.s[o.rd] = fpu::sqrt(a, c.fpscr);
}
// aux bit 0: compare with zero, bit 1: quiet NaNs are invalid, too
FOP(vcmp)
{
    uint32_t a = c.s[o.rd], b = (o.aux & 1) ? 0 : c.s[o.rm], nzcv;
    if (special(c) || fpu::isNan(a) || fpu::isNan(b)) [[unlikely]]
        nzcv = fpu::compare(a, b, o.aux & 2, c.fpscr);
    else
    {
        float x = std::bit_cast<float>(a), y = std::bit_cast<float>(b);
        nzcv = x == y ? 6 : x < y ? 8 : 2;
    }
    c.fpscr = (c.fpscr & 0x0FFFFFFF) | (nzcv << 28);
}

// aux bit 0: signed, bit 1: round towards zero
FOP(vcvtToInt)
{
    c.s[o.rd] = fpu::toFixed(c.s[o.rm], 0, 32, o.aux & 1, o.aux & 2, c.fpscr);
}
inline uint32_t toFloat(Cpu& c, uint32_t v, bool isSigned, int fraction, bool nearest)
{
    bool negative = isSigned && (v >> 31);
    return fpu::fromFixed(negative, negative ? 0u - v : v, fraction, nearest, c.fpscr);
}
FOP(vcvtToFloat)
{
    uint32_t v = c.s[o.rm];
    if (special(c)) [[unlikely]]
    {
        c.s[o.rd] = toFloat(c, v, o.aux & 1, 0, false);
        return;
    }
    int64_t wide = (o.aux & 1) ? (int64_t)(int32_t)v : (int64_t)v;
    float x = 0;
    asm volatile("cvtsi2ssq %1, %0" : "+x"(x) : "r"(wide));
    c.s[o.rd] = std::bit_cast<uint32_t>(x);
}
// Fixed point. sh: fraction bits, aux bit 0: signed, bit 1: 32 bit, bit 2: to fixed
FOP(vcvtFixed)
{
    bool isSigned = o.aux & 1, wide = o.aux & 2;
    uint32_t v = c.s[o.rd];
    if (o.aux & 4)
        v = fpu::toFixed(v, o.sh, wide ? 32 : 16, isSigned, true, c.fpscr);
    else
    {
        if (!wide)
            v = isSigned ? (uint32_t)(int32_t)(int16_t)v : v & 0xFFFF;
        v = toFloat(c, v, isSigned, o.sh, true);
    }
    c.s[o.rd] = v;
}
// aux bit 0: top half, bit 1: to half precision
FOP(vcvtHalf)
{
    int shift = (o.aux & 1) ? 16 : 0;
    if (o.aux & 2)
    {
        uint32_t h = fpu::toHalf(c.s[o.rm], c.fpscr);
        c.s[o.rd] = (c.s[o.rd] & ~(0xFFFFu << shift)) | h << shift;
    }
    else
        c.s[o.rd] = fpu::fromHalf(c.s[o.rm] >> shift & 0xFFFF, c.fpscr);
}
FOP(vmovToCore) { c.r[o.rd] = c.s[o.rn]; }
FOP(vmovFromCore) { c.s[o.rn] = c.r[o.rd]; }
FOP(vmov2ToCore)
{
    c.r[o.rd] = c.s[o.rm];
    c.r[o.rn] = c.s[o.rm + 1];
    c.cycles += 1;
}
FOP(vmov2FromCore)
{
    c.s[o.rm] = c.r[o.rd];
    c.s[o.rm + 1] = c.r[o.rn];
    c.cycles += 1;
}
FOP(vmrs)
{
    if (o.rd == 15)
        c.setApsr((c.fpscr & 0xF0000000) | (c.flagQ << 27));
    else
    {
        c.collectFpuFlags();
        c.r[o.rd] = c.fpscr;
    }
}
FOP(vmsr) { c.clearFpuFlags(), c.fpscr = c.r[o.rd] & 0xF7C0009F; }

// imm: offset, aux: 1 for a double register
FOP(vldr)
{
    uint32_t a = (o.rn == 15 ? c.r[15] & ~3u : c.r[o.rn]) + o.imm;
    if (misaligned(c, a)) [[unlikely]]
        return;
    c.s[o.rd] = c.read<uint32_t>(a);
    if (o.aux)
        c.s[o.rd + 1] = c.read<uint32_t>(a + 4);
    c.cycles += 1 + o.aux;
}
FOP(vstr)
{
    uint32_t a = c.r[o.rn] + o.imm;
    if (misaligned(c, a)) [[unlikely]]
        return;
    c.write<uint32_t>(a, c.s[o.rd]);
    if (o.aux)
        c.write<uint32_t>(a + 4, c.s[o.rd + 1]);
    c.cycles += 1 + o.aux;
}
// imm: number of words, aux bit 0: write back, bit 1: decrement before
FOP(vldm)
{
    uint32_t a = c.r[o.rn];
    uint32_t end = (o.aux & 2) ? a - o.imm * 4 : a + o.imm * 4;
    if (o.aux & 2)
        a = end;
    if (misaligned(c, a)) [[unlikely]]
        return;
    for (uint32_t i = 0; i < o.imm && o.rd + i < 32; i++)
        c.s[o.rd + i] = c.read<uint32_t>(a + i * 4);
    if (o.aux & 1)
        c.r[o.rn] = end;
    c.cycles += o.imm;
}
FOP(vstm)
{
    uint32_t a = c.r[o.rn];
    uint32_t end = (o.aux & 2) ? a - o.imm * 4 : a + o.imm * 4;
    if (o.aux & 2)
        a = end;
    if (misaligned(c, a)) [[unlikely]]
        return;
    for (uint32_t i = 0; i < o.imm && o.rd + i < 32; i++)
        c.write<uint32_t>(a + i * 4, c.s[o.rd + i]);
    if (o.aux & 1)
        c.r[o.rn] = end;
    c.cycles += o.imm;
}

//---------------------------------------------------------------- decoder helpers

inline uint32_t bits(uint32_t v, int hi, int lo) { return (v >> lo) & ((2u << (hi - lo)) - 1); }
inline int32_t signExtend(uint32_t v, int width) { return (int32_t)(v << (32 - width)) >> (32 - width); }

void decodeShift(Op& o, uint32_t type, uint32_t imm5)
{
    o.aux = type;
    o.sh = imm5;
    if (imm5 == 0)
    {
        if (type == 3)
        {
            o.aux = kRrx;
            o.sh = 1;
        }
        else if (type != 0)
            o.sh = 32;
    }
}

// ThumbExpandImm; also reports what happens to the carry flag.
uint32_t expandImm(uint32_t imm12, uint8_t& carryMode)
{
    uint32_t b = imm12 & 0xFF;
    carryMode = 0;
    if ((imm12 >> 10) == 0)
    {
        switch ((imm12 >> 8) & 3)
        {
            case 0: return b;
            case 1: return b | b << 16;
            case 2: return b << 8 | b << 24;
            default: return b * 0x01010101u;
        }
    }
    uint32_t v = std::rotr(0x80u | (imm12 & 0x7F), (int)(imm12 >> 7));
    carryMode = (v >> 31) ? 2 : 1;
    return v;
}

Handler hintHandler(uint32_t number)
{
    return number == 2 ? &entry<wfe> : number == 3 ? &entry<wfi> : number == 4 ? &entry<sev> : &entry<nop>;
}

void decode16(uint32_t pc, uint32_t h, Decoded& o)
{
    uint32_t lo3 = h & 7, mid3 = (h >> 3) & 7, hi3 = (h >> 6) & 7;
    auto alu = [&](const Handler* table, Alu a, uint32_t rd, uint32_t rn, uint32_t rm, uint32_t imm) {
        o.fn = table[a];
        o.rd = rd;
        o.rn = rn;
        o.rm = rm;
        o.imm = imm;
        o.s = 2;
    };
    switch (h >> 11)
    {
        case 0:
        case 1:
        case 2: // shift by immediate
            o.rd = lo3;
            o.rm = mid3;
            o.s = 2;
            decodeShift(o, h >> 11, bits(h, 10, 6));
            o.fn = (o.aux == kLsl && o.sh == 0) ? &entry<aluReg<kMov>> : &entry<aluShift<kMov>>;
            return;
        case 3:
            if (h & 0x400)
                alu(kAluImm, (h & 0x200) ? kSub : kAdd, lo3, mid3, 0, hi3);
            else
                alu(kAluReg, (h & 0x200) ? kSub : kAdd, lo3, mid3, hi3, 0);
            return;
        case 4: alu(kAluImm, kMov, bits(h, 10, 8), 0, 0, h & 0xFF); return;
        case 5:
            alu(kAluImm, kCmp, 0, bits(h, 10, 8), 0, h & 0xFF);
            o.s = 1;
            return;
        case 6: alu(kAluImm, kAdd, bits(h, 10, 8), bits(h, 10, 8), 0, h & 0xFF); return;
        case 7: alu(kAluImm, kSub, bits(h, 10, 8), bits(h, 10, 8), 0, h & 0xFF); return;
        case 8:
            if (!(h & 0x400))
            {
                static const Alu kMap[16] = { kAnd, kEor, kMov, kMov, kMov, kAdc, kSbc, kMov,
                                              kTst, kRsb, kCmp, kCmn, kOrr, kMov, kBic, kMvn };
                uint32_t op = bits(h, 9, 6);
                if (op == 2 || op == 3 || op == 4 || op == 7)
                {
                    o.fn = &entry<shiftByReg>;
                    o.aux = op == 7 ? kRor : op - 2;
                    o.rd = o.rn = lo3;
                    o.rm = mid3;
                    o.s = 2;
                }
                else if (op == 9)
                    alu(kAluImm, kRsb, lo3, mid3, 0, 0);
                else if (op == 13)
                {
                    o.fn = &entry<mul>;
                    o.rd = o.rm = lo3;
                    o.rn = mid3;
                    o.s = 2;
                }
                else
                {
                    alu(kAluReg, kMap[op], lo3, lo3, mid3, 0);
                    if (op == 8 || op == 10 || op == 11)
                        o.s = 1;
                }
                return;
            }
            o.rd = lo3 | ((h >> 4) & 8);
            o.rm = bits(h, 6, 3);
            switch (bits(h, 9, 8))
            {
                case 0: o.fn = o.rd == 15 ? &entry<addPc> : &entry<addHi>; return;
                case 1:
                    o.fn = &entry<aluReg<kCmp>>;
                    o.rn = o.rd;
                    o.s = 1;
                    return;
                case 2: o.fn = o.rd == 15 ? &entry<movPc> : o.rd == 13 ? &entry<movSp> : &entry<movReg>; return;
                default: o.fn = (h & 0x80) ? &entry<blx> : &entry<bx>; return;
            }
        case 9:
            o.fn = &entry<ldrLit<uint32_t>>;
            o.rd = bits(h, 10, 8);
            o.imm = ((pc + 4) & ~3u) + (h & 0xFF) * 4;
            return;
        case 10:
        case 11:
        {
            static const Handler kOps[] = { &entry<strReg<uint32_t>>, &entry<strReg<uint16_t>>, &entry<strReg<uint8_t>>,
                                       &entry<ldrReg<int8_t>>,   &entry<ldrReg<uint32_t>>, &entry<ldrReg<uint16_t>>,
                                       &entry<ldrReg<uint8_t>>,  &entry<ldrReg<int16_t>> };
            o.fn = kOps[bits(h, 11, 9)];
            o.rd = lo3;
            o.rn = mid3;
            o.rm = hi3;
            return;
        }
        case 12:
        case 13:
        case 14:
        case 15:
        case 16:
        case 17:
        {
            static const Handler kOps[] = { &entry<strImm<uint32_t>>, &entry<ldrImm<uint32_t>>, &entry<strImm<uint8_t>>,
                                       &entry<ldrImm<uint8_t>>,  &entry<strImm<uint16_t>>, &entry<ldrImm<uint16_t>> };
            uint32_t k = (h >> 11) - 12;
            o.fn = kOps[k];
            o.rd = lo3;
            o.rn = mid3;
            o.imm = bits(h, 10, 6) << (k < 2 ? 2 : k < 4 ? 0 : 1);
            return;
        }
        case 18:
        case 19:
            o.fn = (h & 0x800) ? &entry<ldrImm<uint32_t>> : &entry<strImm<uint32_t>>;
            o.rd = bits(h, 10, 8);
            o.rn = 13;
            o.imm = (h & 0xFF) * 4;
            return;
        case 20:
            o.fn = &entry<movImm>;
            o.rd = bits(h, 10, 8);
            o.imm = ((pc + 4) & ~3u) + (h & 0xFF) * 4;
            return;
        case 21:
            o.fn = &entry<addWide>;
            o.rd = bits(h, 10, 8);
            o.rn = 13;
            o.imm = (h & 0xFF) * 4;
            return;
        case 22:
        case 23:
        {
            if ((h & 0xF500) == 0xB100) // CBZ, CBNZ
            {
                o.fn = &entry<cbz>;
                o.rn = lo3;
                o.aux = (h >> 11) & 1;
                o.imm = pc + 4 + (bits(h, 7, 3) << 1) + ((h >> 9 & 1) << 6);
                return;
            }
            switch (bits(h, 11, 8))
            {
                case 0:
                    o.fn = &entry<addWide>;
                    o.rd = o.rn = 13;
                    o.imm = (h & 0x7F) * 4;
                    if (h & 0x80)
                        o.imm = 0u - o.imm;
                    return;
                case 2:
                {
                    static const int kKinds[] = { 0, 4, 1, 5 };
                    o.fn = kExtend[kKinds[bits(h, 7, 6)]];
                    o.rd = lo3;
                    o.rm = mid3;
                    o.rn = 15;
                    return;
                }
                case 4:
                case 5:
                    o.fn = &entry<stm>;
                    o.rn = 13;
                    o.imm = (h & 0xFF) | ((h & 0x100) << 6);
                    o.aux = o.sh = 1;
                    return;
                case 6:
                    if ((h & 0xE0) == 0x60)
                    {
                        o.fn = &entry<cps>;
                        o.imm = h & 3;
                        o.aux = (h >> 4) & 1;
                        return;
                    }
                    break;
                case 10:
                {
                    static const Handler kOps[] = { &entry<rev>, &entry<rev16>, nullptr, &entry<revsh> };
                    o.fn = kOps[bits(h, 7, 6)];
                    o.rd = lo3;
                    o.rm = mid3;
                    return;
                }
                case 12:
                case 13:
                    o.fn = &entry<ldm>;
                    o.rn = 13;
                    o.imm = (h & 0xFF) | ((h & 0x100) << 7);
                    o.aux = 1;
                    return;
                case 14:
                    o.fn = &entry<bkpt>;
                    o.imm = h & 0xFF;
                    return;
                case 15:
                    if (h & 15)
                    {
                        o.fn = &entry<itBlock>;
                        o.imm = h & 0xFF;
                    }
                    else
                        o.fn = hintHandler(h >> 4 & 15);
                    return;
                default: break;
            }
            return;
        }
        case 24:
        case 25:
            o.rn = bits(h, 10, 8);
            o.imm = h & 0xFF;
            o.fn = (h & 0x800) ? &entry<ldm> : &entry<stm>;
            o.aux = (h & 0x800) ? !((h >> o.rn) & 1) : 1;
            return;
        case 26:
        case 27:
        {
            uint32_t cond = bits(h, 11, 8);
            if (cond == 15)
                o.fn = &entry<svc>;
            else if (cond != 14)
            {
                o.fn = &entry<branchCond>;
                o.aux = cond;
                o.imm = pc + 4 + signExtend((h & 0xFF) << 1, 9);
            }
            return;
        }
        case 28:
            o.fn = &entry<branch>;
            o.imm = pc + 4 + signExtend((h & 0x7FF) << 1, 12);
            return;
        default: return;
    }
}

Alu aluFromOpcode(uint32_t op, uint32_t rd, uint32_t rn, bool s, bool& valid)
{
    valid = true;
    switch (op)
    {
        case 0: return rd == 15 && s ? kTst : kAnd;
        case 1: return kBic;
        case 2: return rn == 15 ? kMov : kOrr;
        case 3: return rn == 15 ? kMvn : kOrn;
        case 4: return rd == 15 && s ? kTeq : kEor;
        case 8: return rd == 15 && s ? kCmn : kAdd;
        case 10: return kAdc;
        case 11: return kSbc;
        case 13: return rd == 15 && s ? kCmp : kSub;
        case 14: return kRsb;
        default: valid = false; return kAnd;
    }
}

uint32_t vfpExpand(uint32_t imm8)
{
    return ((imm8 & 0x80) << 24) | ((imm8 & 0x40) ? 0x3E000000 : 0x40000000) | ((imm8 & 0x3F) << 19);
}

void decodeVfp(uint32_t h1, uint32_t h2, Decoded& o)
{
    bool dbl = h2 & 0x100;
    uint32_t d = dbl ? ((h1 >> 6 & 1) << 4 | h2 >> 12) : (bits(h2, 15, 12) << 1 | (h1 >> 6 & 1));
    uint32_t n = bits(h1, 3, 0) << 1 | (h2 >> 7 & 1);
    uint32_t m = bits(h2, 3, 0) << 1 | (h2 >> 5 & 1);

    if ((h1 & 0x300) == 0x300)
        return;
    if ((h1 & 0xFE00) == 0xEC00) // load, store, two-register moves
    {
        bool p = h1 & 0x100, u = h1 & 0x80, w = h1 & 0x20, l = h1 & 0x10;
        uint32_t imm8 = h2 & 0xFF;
        if (!p && !u && !w)
        {
            if (!(h1 & 0x40) || (h2 & 0xD0) != 0x10)
                return;
            o.fn = l ? &entry<vmov2ToCore> : &entry<vmov2FromCore>;
            o.rd = bits(h2, 15, 12);
            o.rn = bits(h1, 3, 0);
            o.rm = dbl ? (bits(h2, 3, 0) | (h2 >> 5 & 1) << 4) * 2 : m;
            return;
        }
        if (w && p == u)
            return;
        if (dbl)
        {
            d = ((h1 >> 6 & 1) << 4 | bits(h2, 15, 12)) * 2;
            if (d > 30)
                return;
        }
        o.rd = d;
        o.rn = bits(h1, 3, 0);
        if (p && !w)
        {
            o.fn = l ? &entry<vldr> : &entry<vstr>;
            o.imm = u ? imm8 * 4 : 0u - imm8 * 4;
            o.aux = dbl;
            return;
        }
        o.fn = l ? &entry<vldm> : &entry<vstm>;
        o.imm = dbl ? imm8 & ~1u : imm8;
        o.aux = (w ? 1 : 0) | (p ? 2 : 0);
        return;
    }
    if (h2 & 0x10) // single register transfers
    {
        o.rd = bits(h2, 15, 12);
        bool l = h1 & 0x10;
        uint32_t op = bits(h1, 7, 5);
        if (!dbl && op == 0)
        {
            o.fn = l ? &entry<vmovToCore> : &entry<vmovFromCore>;
            o.rn = n;
        }
        else if (!dbl && op == 7 && bits(h1, 3, 0) == 1)
            o.fn = l ? &entry<vmrs> : &entry<vmsr>;
        else if (dbl && (op & 6) == 0 && !(h2 & 0x60)) // VMOV.32 Dn[x]
        {
            o.fn = l ? &entry<vmovToCore> : &entry<vmovFromCore>;
            o.rn = (bits(h1, 3, 0) | (h2 >> 7 & 1) << 4) * 2 + (op & 1);
            if (o.rn > 31)
                o.fn = nullptr;
        }
        return;
    }
    if (dbl)
        return; // no double precision arithmetic on this core

    o.rd = d;
    o.rn = n;
    o.rm = m;
    bool op6 = h2 & 0x40;
    switch (bits(h1, 7, 4) & 0xB)
    {
        case 0:
            o.fn = &entry<vmla>;
            o.aux = op6 ? 1 : 0;
            return;
        case 1: // VNMLS: -d + n*m, VNMLA: -d - n*m
            o.fn = &entry<vmla>;
            o.aux = op6 ? 3 : 2;
            return;
        case 2: o.fn = op6 ? &entry<vnmul> : &entry<vmul>; return;
        case 3: o.fn = op6 ? &entry<vsub> : &entry<vadd>; return;
        case 8: o.fn = op6 ? nullptr : &entry<vdiv>; return;
        case 9: // VFNMS: -d + n*m, VFNMA: -d - n*m
            o.fn = &entry<vfma>;
            o.aux = op6 ? 3 : 2;
            return;
        case 10:
            o.fn = &entry<vfma>;
            o.aux = op6 ? 1 : 0;
            return;
        default: break;
    }
    if (!op6)
    {
        o.fn = &entry<vmovImm>;
        o.imm = vfpExpand(bits(h1, 3, 0) << 4 | (h2 & 15));
        return;
    }
    bool top = h2 & 0x80;
    uint32_t opc2 = bits(h1, 3, 0);
    switch (opc2)
    {
        case 0: o.fn = top ? &entry<vabs> : &entry<vmovReg>; return;
        case 1: o.fn = top ? &entry<vsqrt> : &entry<vneg>; return;
        case 2:
        case 3:
            o.fn = &entry<vcvtHalf>;
            o.aux = (top ? 1 : 0) | (opc2 == 3 ? 2 : 0);
            return;
        case 4:
        case 5:
            o.fn = &entry<vcmp>;
            o.aux = (opc2 == 5 ? 1 : 0) | (top ? 2 : 0);
            return;
        case 8:
            o.fn = &entry<vcvtToFloat>;
            o.aux = top;
            return;
        case 12:
        case 13:
            o.fn = &entry<vcvtToInt>;
            o.aux = (opc2 & 1) | (top ? 2 : 0);
            return;
        case 10:
        case 11:
        case 14:
        case 15:
        {
            o.fn = &entry<vcvtFixed>;
            uint32_t size = top ? 32 : 16;
            uint32_t imm = bits(h2, 3, 0) << 1 | (h2 >> 5 & 1);
            o.sh = size - imm;
            o.aux = ((opc2 & 1) ? 0 : 1) | (top ? 2 : 0) | ((opc2 & 4) ? 4 : 0);
            return;
        }
        default: return;
    }
}

template<typename T>
Handler storeMode(int mode)
{
    static const Handler kModes[] = { &entry<strImm<T>>, &entry<strPre<T>>, &entry<strPost<T>>, &entry<strReg<T>> };
    return kModes[mode];
}
template<typename T>
Handler loadMode(int mode)
{
    static const Handler kModes[] = { &entry<ldrImm<T>>, &entry<ldrPre<T>>, &entry<ldrPost<T>>, &entry<ldrReg<T>> };
    return kModes[mode];
}

void decodeLoadStore(uint32_t pc, uint32_t h1, uint32_t h2, Decoded& o)
{
    uint32_t size = bits(h1, 6, 5);
    bool load = h1 & 0x10, isSigned = h1 & 0x100;
    o.rn = bits(h1, 3, 0);
    o.rd = bits(h2, 15, 12);
    if (size == 3 || (size == 2 && isSigned) || (!load && (isSigned || o.rn == 15)))
        return;
    auto pickLoad = [&](int mode) -> Handler {
        if (size == 0)
            return isSigned ? loadMode<int8_t>(mode) : loadMode<uint8_t>(mode);
        if (size == 1)
            return isSigned ? loadMode<int16_t>(mode) : loadMode<uint16_t>(mode);
        return loadMode<uint32_t>(mode);
    };
    auto pickStore = [&](int mode) -> Handler {
        return size == 0 ? storeMode<uint8_t>(mode)
                         : size == 1 ? storeMode<uint16_t>(mode) : storeMode<uint32_t>(mode);
    };
    bool hint = load && o.rd == 15 && size != 2; // PLD, PLI and unallocated ones
    if (hint && o.rn == 15)
    {
        o.fn = &entry<nop>;
        return;
    }
    if (load && o.rn == 15)
    {
        uint32_t base = (pc + 4) & ~3u, off = h2 & 0xFFF;
        o.imm = (h1 & 0x80) ? base + off : base - off;
        static const Handler kLit[] = { &entry<ldrLit<uint8_t>>, &entry<ldrLit<uint16_t>>, &entry<ldrLit<uint32_t>> };
        static const Handler kLitS[] = { &entry<ldrLit<int8_t>>, &entry<ldrLit<int16_t>> };
        o.fn = isSigned ? kLitS[size] : kLit[size];
        return;
    }
    int mode;
    if (h1 & 0x80)
    {
        o.imm = h2 & 0xFFF;
        mode = 0;
    }
    else if (h2 & 0x800)
    {
        bool p = h2 & 0x400, u = h2 & 0x200, w = h2 & 0x100;
        o.imm = u ? h2 & 0xFF : 0u - (h2 & 0xFF);
        mode = !p ? 2 : w ? 1 : 0;
        if (!p && !w)
            return;
    }
    else
    {
        if (h2 & 0x7C0)
            return;
        o.rm = h2 & 15;
        o.sh = bits(h2, 5, 4);
        mode = 3;
    }
    o.fn = hint ? &entry<nop> : load ? pickLoad(mode) : pickStore(mode);
}

void decode32(uint32_t pc, uint32_t h1, uint32_t h2, Decoded& o)
{
    uint32_t op1 = bits(h1, 12, 11);
    uint32_t rn = h1 & 15, rd = bits(h2, 11, 8), rm = h2 & 15, rt = bits(h2, 15, 12);

    if (op1 == 1)
    {
        if (h1 & 0x400) // coprocessor
        {
            if ((h2 & 0xE00) == 0xA00 && !(h1 & 0x1000))
                decodeVfp(h1, h2, o);
            return;
        }
        if (h1 & 0x200) // data processing, shifted register
        {
            uint32_t op = bits(h1, 8, 5);
            bool s = h1 & 0x10;
            uint32_t type = bits(h2, 5, 4), imm5 = bits(h2, 14, 12) << 2 | bits(h2, 7, 6);
            o.rd = rd;
            o.rn = rn;
            o.rm = rm;
            o.s = s;
            decodeShift(o, type, imm5);
            if (op == 6)
            {
                if (s || (h2 & 0x10))
                    return;
                o.fn = &entry<pkh>;
                o.ra = (h2 & 0x20) ? 1 : 0;
                return;
            }
            bool valid;
            Alu a = aluFromOpcode(op, rd, rn, s, valid);
            if (valid)
                o.fn = (o.aux == kLsl && o.sh == 0 ? kAluReg : kAluShift)[a];
            return;
        }
        if (!(h1 & 0x40)) // load and store multiple
        {
            uint32_t op = bits(h1, 8, 7);
            if (op != 1 && op != 2)
                return;
            o.fn = (h1 & 0x10) ? &entry<ldm> : &entry<stm>;
            o.rn = rn;
            o.imm = h2;
            o.aux = (h1 & 0x20) ? 1 : 0;
            o.sh = op == 2;
            return;
        }
        // dual, exclusive, table &entry<branch>
        bool p = h1 & 0x100, u = h1 & 0x80, w = h1 & 0x20, l = h1 & 0x10;
        o.rn = rn;
        if (p || w)
        {
            o.fn = l ? &entry<ldrd> : &entry<strd>;
            o.rd = rt;
            o.ra = rd;
            o.imm = (h2 & 0xFF) * 4;
            if (!u)
                o.imm = 0u - o.imm;
            o.aux = (p ? 1 : 0) | (w ? 2 : 0);
            return;
        }
        if (!u)
        {
            o.imm = (h2 & 0xFF) * 4;
            if (l)
            {
                o.fn = &entry<ldrex<uint32_t>>;
                o.rd = rt;
            }
            else
            {
                o.fn = &entry<strex<uint32_t>>;
                o.rd = rd;
                o.ra = rt;
            }
            return;
        }
        uint32_t op = bits(h2, 7, 4);
        if (l && op <= 1)
        {
            o.fn = &entry<tableBranch>;
            o.rm = rm;
            o.aux = op;
        }
        else if (l && (op == 4 || op == 5))
        {
            o.fn = op == 4 ? &entry<ldrex<uint8_t>> : &entry<ldrex<uint16_t>>;
            o.rd = rt;
        }
        else if (!l && (op == 4 || op == 5))
        {
            o.fn = op == 4 ? &entry<strex<uint8_t>> : &entry<strex<uint16_t>>;
            o.rd = rm;
            o.ra = rt;
        }
        return;
    }

    if (op1 == 2)
    {
        if (h2 & 0x8000) // branches and system
        {
            uint32_t sgn = h1 >> 10 & 1, j1 = h2 >> 13 & 1, j2 = h2 >> 11 & 1;
            if ((h2 & 0x1000) || (h2 & 0x4000))
            {
                uint32_t i1 = !(j1 ^ sgn), i2 = !(j2 ^ sgn);
                uint32_t imm = sgn << 24 | i1 << 23 | i2 << 22 | (h1 & 0x3FF) << 12 | (h2 & 0x7FF) << 1;
                if ((h2 & 0x4000) && !(h2 & 0x1000))
                    return; // BLX immediate does not exist here
                o.fn = (h2 & 0x4000) ? &entry<branchLink> : &entry<branch>;
                o.imm = pc + 4 + signExtend(imm, 25);
                return;
            }
            uint32_t cond = bits(h1, 9, 6);
            if (cond < 14)
            {
                uint32_t imm = sgn << 20 | j2 << 19 | j1 << 18 | (h1 & 0x3F) << 12 | (h2 & 0x7FF) << 1;
                o.fn = &entry<branchCond>;
                o.aux = cond;
                o.imm = pc + 4 + signExtend(imm, 21);
                return;
            }
            uint32_t op = bits(h1, 10, 4);
            if (op == 0x38 || op == 0x39)
            {
                o.fn = &entry<Exec::msr>;
                o.rn = rn;
                o.imm = h2 & 0xFF;
                o.aux = bits(h2, 11, 10);
            }
            else if (op == 0x3E || op == 0x3F)
            {
                o.fn = &entry<mrs>;
                o.rd = rd;
                o.imm = h2 & 0xFF;
            }
            else if (op == 0x3A)
                o.fn = hintHandler((h2 & 0x700) ? 0 : h2 & 0xFF);
            else if (op == 0x3B)
                o.fn = (h2 & 0xF0) == 0x20 ? &entry<clrex> : &entry<nop>; // barriers need no work here
            return;
        }
        uint32_t imm12 = (h1 >> 10 & 1) << 11 | bits(h2, 14, 12) << 8 | (h2 & 0xFF);
        o.rd = rd;
        o.rn = rn;
        if (!(h1 & 0x200)) // modified immediate
        {
            bool s = h1 & 0x10, valid;
            Alu a = aluFromOpcode(bits(h1, 8, 5), rd, rn, s, valid);
            if (!valid)
                return;
            o.s = s;
            o.imm = expandImm(imm12, o.aux);
            o.fn = kAluImm[a];
            return;
        }
        uint32_t imm5 = bits(h2, 14, 12) << 2 | bits(h2, 7, 6), low5 = h2 & 31;
        switch (bits(h1, 8, 4))
        {
            case 0:
            case 10:
            {
                uint32_t off = bits(h1, 8, 4) == 0 ? imm12 : 0u - imm12;
                if (rn == 15)
                {
                    o.fn = &entry<movImm>;
                    o.imm = ((pc + 4) & ~3u) + off;
                }
                else
                {
                    o.fn = &entry<addWide>;
                    o.imm = off;
                }
                return;
            }
            case 4:
                o.fn = &entry<movImm>;
                o.imm = rn << 12 | imm12;
                return;
            case 12:
                o.fn = &entry<movt>;
                o.imm = (rn << 12 | imm12) << 16;
                return;
            case 16:
            case 18:
                if ((h1 & 0x20) && imm5 == 0)
                {
                    o.fn = &entry<ssat16>;
                    o.imm = (h2 & 15) + 1;
                    return;
                }
                o.fn = &entry<ssat>;
                o.imm = low5 + 1;
                decodeShift(o, (h1 & 0x20) ? kAsr : kLsl, imm5);
                return;
            case 24:
            case 26:
                if ((h1 & 0x20) && imm5 == 0)
                {
                    o.fn = &entry<usat16>;
                    o.imm = h2 & 15;
                    return;
                }
                o.fn = &entry<usat>;
                o.imm = low5;
                decodeShift(o, (h1 & 0x20) ? kAsr : kLsl, imm5);
                return;
            case 20:
                o.fn = &entry<sbfx>;
                if (imm5 + low5 > 31)
                {
                    o.fn = nullptr;
                    return;
                }
                o.aux = 31 - imm5 - low5; // left shift
                o.sh = 31 - low5;         // arithmetic right shift
                return;
            case 22:
                if (low5 < imm5)
                    return;
                o.fn = &entry<bfi>;
                o.sh = imm5;
                o.imm = (2u << (low5 - imm5)) - 1;
                return;
            case 28:
                o.fn = &entry<ubfx>;
                o.sh = imm5;
                o.imm = (2u << low5) - 1;
                return;
            default: return;
        }
    }

    // op1 == 3
    if (h1 & 0x400)
    {
        return; // coprocessor 2 space, unused on this core
    }
    if (!(h1 & 0x200))
    {
        decodeLoadStore(pc, h1, h2, o);
        return;
    }
    o.rd = rd;
    o.rn = rn;
    o.rm = rm;
    uint32_t op2 = bits(h2, 7, 4);
    if (!(h1 & 0x100)) // data processing, register
    {
        if (rt != 15)
            return;
        uint32_t op = bits(h1, 7, 4);
        if (op2 == 0 && op < 8)
        {
            o.fn = &entry<shiftByReg>;
            o.aux = op >> 1;
            o.s = op & 1;
        }
        else if ((op2 & 8) && op < 6)
        {
            o.fn = kExtend[op];
            o.sh = (op2 & 3) * 8;
        }
        else if (op >= 8 && !(op2 & 8))
        {
            if ((op2 & 3) == 3 || (op & 7) == 3 || (op & 7) == 7)
                return;
            o.fn = &entry<parallel>;
            o.imm = op & 7;
            o.aux = op2;
        }
        else if (op >= 8 && (op2 & 12) == 8)
        {
            uint32_t k = op2 & 3;
            if (op == 8)
            {
                o.fn = &entry<qadd>;
                // QADD, QDADD, QSUB, QDSUB
                o.aux = (k & 1 ? 2 : 0) | (k & 2 ? 1 : 0);
            }
            else if (op == 9)
            {
                static const Handler kOps[] = { &entry<rev>, &entry<rev16>, &entry<rbit>, &entry<revsh> };
                o.fn = kOps[k];
            }
            else if (op == 10 && k == 0)
                o.fn = &entry<sel>;
            else if (op == 11 && k == 0)
                o.fn = &entry<clz>;
        }
        return;
    }
    uint32_t op = bits(h1, 6, 4);
    if (!(h1 & 0x80)) // 32-bit multiplies
    {
        o.ra = rt;
        static const uint8_t kLastOp2[] = { 1, 3, 1, 1, 1, 1, 1, 0 };
        if (op2 > kLastOp2[op] || (op == 0 && op2 == 1 && rt == 15))
            return;
        switch (op)
        {
            case 0:
                o.fn = (op2 & 1) ? &entry<mls> : rt == 15 ? &entry<mul> : &entry<mla>;
                return;
            case 1:
                o.fn = &entry<smlaxy>;
                o.aux = op2 & 3;
                return;
            case 2:
            case 4:
                o.fn = &entry<smlad>;
                o.aux = (op2 & 1) | (op == 4 ? 2 : 0);
                return;
            case 3:
                o.fn = &entry<smlaw>;
                o.aux = op2 & 1;
                return;
            case 5:
            case 6:
                o.fn = &entry<smmla>;
                o.aux = (op2 & 1) | (op == 6 ? 2 : 0);
                return;
            default: o.fn = &entry<usad8>; return;
        }
    }
    // long multiplies and divisions
    o.rd = rt;
    o.ra = rd;
    if ((op < 4 && op2 != ((op & 1) ? 15 : 0)) || (op == 6 && op2 != 0 && op2 != 6))
        return;
    switch (op)
    {
        case 0: o.fn = &entry<smull>; return;
        case 1:
            o.fn = &entry<sdiv>;
            o.rd = rd;
            return;
        case 2: o.fn = &entry<umull>; return;
        case 3:
            o.fn = &entry<udiv>;
            o.rd = rd;
            return;
        case 4:
            if (op2 == 0)
                o.fn = &entry<smlal>;
            else if ((op2 & 12) == 8)
            {
                o.fn = &entry<smlalxy>;
                o.aux = op2 & 3;
            }
            else if ((op2 & 14) == 12)
            {
                o.fn = &entry<smlald>;
                o.aux = op2 & 1;
            }
            return;
        case 5:
            if ((op2 & 14) == 12)
            {
                o.fn = &entry<smlald>;
                o.aux = 2 | (op2 & 1);
            }
            return;
        case 6: o.fn = op2 == 6 ? &entry<umaal> : &entry<umlal>; return;
        default: return;
    }
}

} // namespace

// Branches, and loads with the program counter as a target
static bool writesPc(const Decoded& o)
{
    static const Handler kBranches[] = { &entry<addPc>, &entry<movPc>, &entry<branch>, &entry<branchCond>,
                                         &entry<branchLink>, &entry<bx>, &entry<blx>, &entry<cbz>,
                                         &entry<tableBranch> };
    for (Handler h : kBranches)
        if (o.fn == h)
            return true;
    if (o.fn == &entry<ldm>)
        return o.imm & 0x8000;
    // Only word loads can have this target, see decodeLoadStore.
    return o.rd == 15 && (o.fn == &entry<ldrImm<uint32_t>> || o.fn == &entry<ldrPre<uint32_t>> ||
                          o.fn == &entry<ldrPost<uint32_t>> || o.fn == &entry<ldrReg<uint32_t>> ||
                          o.fn == &entry<ldrLit<uint32_t>>);
}

// The low two bits of the stack pointer are always zero.
template<Fn F>
OP(toSp)
{
    F(c, o);
    c.r[13] &= ~3u;
}
static void keepSpAligned(Decoded& o)
{
#define TO_SP(...) { &entry<__VA_ARGS__>, &entry<toSp<__VA_ARGS__>> }
    static const Handler kVersions[][2] = {
        TO_SP(addWide), TO_SP(aluImm<kAdd>), TO_SP(aluReg<kAdd>), TO_SP(aluShift<kAdd>),
        TO_SP(aluImm<kSub>), TO_SP(aluReg<kSub>), TO_SP(aluShift<kSub>), TO_SP(aluReg<kMov>),
        TO_SP(ldrImm<uint32_t>), TO_SP(ldrPre<uint32_t>), TO_SP(ldrPost<uint32_t>), TO_SP(ldrReg<uint32_t>),
        TO_SP(ldrLit<uint32_t>)
    };
#undef TO_SP
    if (o.rn == 13 && o.fn == &entry<addWide> && !(o.imm & 3))
        return;
    for (auto& v : kVersions)
        if (o.fn == v[0])
        {
            o.fn = v[1];
            return;
        }
}

StepFn decode(Cpu& c, uint32_t pc, Op& op)
{
    Decoded o;
    o.len = 2;
    if (!c.readMap[pc >> 16])
    {
        o.fn = &entry<unmappedCode>;
        o.imm = pc;
        return o.finish(op);
    }
    uint32_t h1 = c.read<uint16_t>(pc), h2 = 0;
    if ((h1 >> 11) >= 29)
    {
        o.len = 4;
        h2 = c.read<uint16_t>(pc + 2);
        decode32(pc, h1, h2, o);
    }
    else
        decode16(pc, h1, o);
    if (!o.fn)
    {
        uint8_t len = o.len;
        o = Decoded{};
        o.len = len;
        o.fn = &entry<undefined>;
        o.imm = h1 << 16 | h2;
        o.aux = len == 4 && (h1 & 0xEC00) == 0xEC00;
    }
    if (o.rd == 13)
        keepSpAligned(o);
    o.jumps = writesPc(o);
    return o.finish(op);
}
