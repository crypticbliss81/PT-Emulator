// Exception tests for the processor core: faults, priorities, stacking, sleep.
// Each case sets up the registers, runs a few hand-assembled instructions and
// compares with what the ARMv7-M manual says about the outcome.
#include "../src/cpu.h"

#include <cstdio>
#include <functional>
#include <initializer_list>
#include <string>

namespace
{
constexpr uint32_t kVectors = 0x20000000, kHandlers = 0x20001000, kCode = 0x20002000, kStack = 0x20008000;
constexpr uint32_t kProcessStack = 0x2000A000, kNowhere = 0x60000000;

struct TestIo : IoBus
{
    Cpu* cpu = nullptr;
    uint32_t ioRead(uint32_t a, int) override
    {
        if (a >= kNowhere)
            cpu->fault("expected by the test", a);
        return 0x12345678;
    }
    void ioWrite(uint32_t a, uint32_t, int) override
    {
        if (a >= kNowhere)
            cpu->fault("expected by the test", a);
    }
    void runEvents() override {}
    void systemReset() override {}
};

struct Bench
{
    std::unique_ptr<Cpu> cpu = std::make_unique<Cpu>();
    TestIo io;
    Cpu& c = *cpu;
    std::string name;
    int cases = 0, failures = 0;

    // Starts a case: code at kCode, every handler is a BX LR.
    void begin(const char* title, std::initializer_list<uint16_t> code)
    {
        name = title;
        cases++;
        c.reset();
        c.io = &io;
        io.cpu = &c;
        c.faultCount = 1000; // no messages
        c.cycles = 0;
        c.vtor = kVectors;
        c.cpacr = 0xF00000;
        for (int i = 1; i < Cpu::kNumExceptions; i++)
        {
            c.write<uint32_t>(kVectors + i * 4, handler(i) | 1);
            put(handler(i), { 0x4770, 0xE7FE });
        }
        put(kCode, code);
        for (int i = 0; i < 13; i++)
            c.r[i] = 0x1000 + i;
        c.r[13] = kStack;
        c.r[14] = 0xABCD0001;
        c.npc = kCode;
    }
    static uint32_t handler(int exc) { return kHandlers + exc * 8; }
    void put(uint32_t a, std::initializer_list<uint16_t> code)
    {
        for (uint16_t h : code)
        {
            c.write<uint16_t>(a, h);
            c.invalidateCode(a, 2);
            a += 2;
        }
    }
    // One instruction; the entry into an exception counts as one, too
    void step(int n = 1)
    {
        while (n--)
            c.run(c.cycles + 1);
    }
    void expect(const char* what, uint32_t is, uint32_t wanted)
    {
        if (is == wanted)
            return;
        failures++;
        printf("FAILED %s: %s is %08X, not %08X\n", name.c_str(), what, is, wanted);
    }
    uint32_t stacked(int index) { return c.read<uint32_t>(c.r[13] + index * 4); } // r0-r3, r12, lr, pc, xpsr
};

// Runs one failing instruction and checks the exception that follows.
void faultCase(Bench& b, int exc, uint32_t cfsr, uint32_t pc)
{
    Cpu& c = b.c;
    b.step(2);
    b.expect("exception", c.ipsr, exc);
    b.expect("CFSR", c.cfsr, cfsr);
    b.expect("stacked pc", b.stacked(6), pc);
    b.expect("HFSR", c.hfsr, exc == 3 ? 0x40000000 : 0);
    b.step(); // the BX LR of the handler
    b.expect("pc after the return", c.npc, pc);
    b.expect("sp after the return", c.r[13], kStack);
}

void faults(Bench& b)
{
    Cpu& c = b.c;
    const uint32_t kAllHandlers = 0x70000;

    for (bool enabled : { true, false })
    {
        auto start = [&](const char* title, std::initializer_list<uint16_t> code) {
            b.begin(title, code);
            c.shcsr = enabled ? kAllHandlers : 0;
        };
        int usage = enabled ? 6 : 3, bus = enabled ? 5 : 3;

        start("LDM from an odd address", { 0xC90C }); // ldm r1!, {r2, r3}
        c.r[1] = kStack + 0x101;
        faultCase(b, usage, kUnaligned, kCode);
        b.expect("r1", c.r[1], kStack + 0x101);
        b.expect("r2", c.r[2], 0x1002);

        start("STRD to a halfword address", { 0xE9C1, 0x2300 }); // strd r2, r3, [r1]
        c.r[1] = kStack + 0x102;
        faultCase(b, usage, kUnaligned, kCode);

        start("VLDR from an odd address", { 0xED91, 0x0A00 }); // vldr s0, [r1]
        c.r[1] = kStack + 0x101;
        c.s[0] = 77;
        c.fpccr = 0; // keeps the short stack frame
        faultCase(b, usage, kUnaligned, kCode);
        b.expect("s0", c.s[0], 77);

        start("LDR with write-back from nowhere", { 0xF851, 0x2F08 }); // ldr r2, [r1, #8]!
        c.r[1] = kNowhere;
        faultCase(b, bus, kDataError | 0x8000, kCode);
        b.expect("BFAR", c.bfar, kNowhere + 8);
        b.expect("r1", c.r[1], kNowhere);
        b.expect("r2", c.r[2], 0x1002);

        start("STR to nowhere, buffered", { 0x600A, 0xBF00 }); // str r2, [r1]
        c.r[1] = kNowhere;
        faultCase(b, bus, kLateWriteError, kCode + 2);

        start("STR to nowhere, buffer off", { 0x600A, 0xBF00 });
        c.r[1] = kNowhere;
        c.actlr = 2;
        faultCase(b, bus, kDataError | 0x8000, kCode);

        start("undefined instruction", { 0xDE00 });
        faultCase(b, usage, kUndefinedCode, kCode);
        start("undefined 32-bit instruction", { 0xF7F0, 0xA000 });
        faultCase(b, usage, kUndefinedCode, kCode);
        start("unknown coprocessor", { 0xEE00, 0x0510 });
        faultCase(b, usage, kNoCoprocessor, kCode);
        start("FPU switched off", { 0xEE31, 0x0A82 }); // vadd.f32 s0, s3, s4
        c.cpacr = 0;
        faultCase(b, usage, kNoCoprocessor, kCode);
        b.expect("FPCA", c.control & 4, 0);

        start("SDIV by zero with trap", { 0xFB91, 0xF0F2 }); // sdiv r0, r1, r2
        c.r[2] = 0;
        c.ccr |= 16;
        faultCase(b, usage, kDivideByZeroTrap, kCode);
        b.expect("r0", c.r[0], 0x1000);

        start("unaligned LDR with trap", { 0x680A }); // ldr r2, [r1]
        c.r[1] = kStack + 0x101;
        c.ccr |= 8;
        faultCase(b, usage, kUnaligned, kCode);
        b.expect("r2", c.r[2], 0x1002);

        start("unaligned LDR from a peripheral", { 0x680A });
        c.r[1] = 0x40000001;
        faultCase(b, usage, kUnaligned, kCode);

        start("code fetch from nowhere", { 0x4708 }); // bx r1
        c.r[1] = kNowhere | 1;
        b.step();
        faultCase(b, bus, kFetchError, kNowhere);
        start("code fetch from a peripheral", { 0x4708 });
        c.r[1] = 0x40000001;
        b.step();
        faultCase(b, enabled ? 4 : 3, kExecuteNever, 0x40000000);
    }

    b.begin("SDIV by zero without trap", { 0xFB91, 0xF0F2 });
    c.r[2] = 0;
    b.step();
    b.expect("r0", c.r[0], 0);
    b.expect("CFSR", c.cfsr, 0);

    b.begin("BX to an even address", { 0x4708 }); // bx r1
    b.put(b.handler(6), { 0xE7FE });              // b .
    c.r[1] = kCode + 0x100;
    c.shcsr = kAllHandlers;
    b.step(2);
    b.expect("exception", c.ipsr, 6);
    b.expect("CFSR", c.cfsr, kInvalidState);
    b.expect("stacked pc", b.stacked(6), kCode + 0x100);
    b.expect("stacked T bit", b.stacked(7) >> 24 & 1, 0);

    b.begin("fault inside an IT block", { 0xBF04, 0x680A, 0x1C40 }); // itt eq; ldr r2, [r1]; adds r0, r0, #1
    b.put(b.handler(5), { 0xE7FE });
    c.r[1] = kNowhere;
    c.flagZ = 0;
    c.shcsr = kAllHandlers;
    b.step(3);
    b.expect("exception", c.ipsr, 5);
    b.expect("stacked pc", b.stacked(6), kCode + 2);
    b.expect("stacked IT state", b.stacked(7) & 0x0600FC00, 0x04u << 8);
    b.expect("IT state of the handler", c.itstate, 0);
    // Repair the pointer and go back: both instructions of the block have to run.
    c.write<uint32_t>(c.r[13] + 4, kStack + 0x200);
    c.write<uint32_t>(kStack + 0x200, 4711);
    b.put(b.handler(5), { 0x4770 });
    b.step(3);
    b.expect("r2", c.r[2], 4711);
    b.expect("r0", c.r[0], 0x1001);
    b.expect("pc", c.npc, kCode + 6);

    b.begin("breakpoint without debugger", { 0xBE00 });
    b.put(b.handler(3), { 0xE7FE });
    b.step(2);
    b.expect("exception", c.ipsr, 3);
    b.expect("HFSR", c.hfsr, 0x80000000);
    b.expect("stacked pc", b.stacked(6), kCode);

    b.begin("fault inside the HardFault handler", { 0xDE00 });
    b.put(b.handler(3), { 0xDE00 });
    b.step(3);
    b.expect("lockup", c.lockedUp, 1);
    uint64_t count = c.instructions;
    b.step(3);
    b.expect("instructions after the lockup", (uint32_t)(c.instructions - count), 0);

    b.begin("UsageFault that cannot interrupt", { 0xDE00 });
    c.shcsr = kAllHandlers;
    c.primask = 1;
    b.put(b.handler(3), { 0xE7FE });
    b.step(2);
    b.expect("exception", c.ipsr, 3);
    b.expect("HFSR", c.hfsr, 0x40000000);
}

void exceptions(Bench& b)
{
    Cpu& c = b.c;

    b.begin("SVC", { 0xDF05, 0xBF00 });
    b.put(b.handler(11), { 0xE7FE });
    b.step(2);
    b.expect("exception", c.ipsr, 11);
    b.expect("stacked pc", b.stacked(6), kCode + 2);
    b.expect("stacked r3", b.stacked(3), 0x1003);
    b.expect("stacked r12", b.stacked(4), 0x100C);
    b.expect("stacked lr", b.stacked(5), 0xABCD0001);
    b.expect("sp", c.r[13], kStack - 32);
    b.expect("lr", c.r[14], 0xFFFFFFF9);

    b.begin("SVC with PRIMASK", { 0xDF05, 0xBF00 });
    b.put(b.handler(3), { 0xE7FE });
    c.primask = 1;
    b.step(2);
    b.expect("exception", c.ipsr, 3);
    b.expect("stacked pc", b.stacked(6), kCode);
    b.expect("HFSR", c.hfsr, 0x40000000);

    b.begin("stack alignment", { 0xDF05, 0xBF00 });
    b.put(b.handler(11), { 0xE7FE });
    c.r[13] = kStack - 4;
    b.step(2);
    b.expect("sp", c.r[13], kStack - 40);
    b.expect("stacked bit 9", b.stacked(7) >> 9 & 1, 1);
    b.put(b.handler(11), { 0x4770 });
    b.step();
    b.expect("sp after the return", c.r[13], kStack - 4);
    b.expect("pc", c.npc, kCode + 2);

    b.begin("floating point context", { 0xEE31, 0x0A82, 0xDF05, 0xBF00 }); // vadd.f32 s0, s3, s4; svc
    b.put(b.handler(11), { 0xE7FE });
    for (int i = 0; i < 32; i++)
        c.s[i] = 0x3F800000 + i;
    b.step(3);
    uint32_t sum = c.s[0], flags = c.fpscr;
    b.expect("inexact flag", flags, 16);
    b.expect("lr", c.r[14], 0xFFFFFFE9);
    b.expect("sp", c.r[13], kStack - 0x68);
    b.expect("stacked s0", b.stacked(8), sum);
    b.expect("stacked s15", b.stacked(23), 0x3F80000F);
    b.expect("stacked FPSCR", b.stacked(24), flags);
    b.expect("FPCA", c.control & 4, 0);
    c.s[0] = c.s[15] = c.fpscr = 0; // the handler may do this
    c.s[16] = 99;                   // this one is not saved
    b.put(b.handler(11), { 0x4770 });
    b.step();
    b.expect("s0", c.s[0], sum);
    b.expect("s15", c.s[15], 0x3F80000F);
    b.expect("s16", c.s[16], 99);
    b.expect("FPSCR", c.fpscr, flags);
    b.expect("FPCA", c.control & 4, 4);
    b.expect("sp", c.r[13], kStack);

    b.begin("new context takes FPDSCR", { 0xEE31, 0x0A82 });
    c.fpdscr = 0x01C00000;
    b.step();
    b.expect("FPSCR", c.fpscr & 0x07C00000, 0x01C00000);

    b.begin("process stack", { 0xDF05, 0xBF00 });
    b.put(b.handler(11), { 0xE7FE });
    c.r[0] = kProcessStack;
    c.r[1] = 2;
    b.put(kCode, { 0xF380, 0x8809, 0xF381, 0x8814, 0xDF05, 0xBF00 }); // msr psp, r0; msr control, r1; svc
    b.step(2);
    b.expect("sp", c.r[13], kProcessStack);
    b.step(2);
    b.expect("lr", c.r[14], 0xFFFFFFFD);
    b.expect("sp of the handler", c.r[13], kStack);
    b.expect("stacked pc", c.read<uint32_t>(kProcessStack - 32 + 24), kCode + 10);
    b.put(b.handler(11), { 0x4770 });
    b.step();
    b.expect("sp after the return", c.r[13], kProcessStack);
    b.expect("CONTROL", c.control, 2);

    b.begin("invalid exception return", { 0xDF05, 0xBF00 });
    b.put(b.handler(11), { 0x4708 }); // bx r1
    b.put(b.handler(6), { 0xE7FE });
    c.r[1] = 0xFFFFFFF1; // back to a handler, but there is none
    c.shcsr = 0x70000;
    c.prio[11] = 0x80;
    b.step(4);
    b.expect("exception", c.ipsr, 6);
    b.expect("CFSR", c.cfsr, kInvalidReturn);
}

void priorities(Bench& b)
{
    Cpu& c = b.c;
    auto interrupts = [&](const char* title) {
        b.begin(title, { 0xE7FE });
        for (int irq = 0; irq < 8; irq++)
        {
            c.enabled[16 + irq] = true;
            b.put(b.handler(16 + irq), { 0xE7FE });
        }
    };
    interrupts("priority order");
    c.prio[16] = 0x80;
    c.prio[17] = 0x40;
    c.prio[18] = 0x40;
    for (int irq : { 0, 2, 1 })
        c.pulseIrq(irq);
    b.step();
    b.expect("most urgent, then lowest number", c.ipsr, 17);
    b.step(3);
    b.expect("equal priority does not interrupt", c.ipsr, 17);
    b.put(b.handler(17), { 0x4770 });
    b.step(2);
    b.expect("second", c.ipsr, 18);
    b.put(b.handler(18), { 0x4770 });
    b.step(2);
    b.expect("third", c.ipsr, 16);
    b.put(b.handler(16), { 0x4770 });
    b.step();
    b.expect("back in the program", c.ipsr, 0);
    b.expect("pc", c.npc, kCode);
    b.expect("sp", c.r[13], kStack);

    interrupts("preemption");
    c.prio[16] = 0x80;
    c.prio[17] = 0x40;
    c.pulseIrq(0);
    b.step(2);
    b.expect("first", c.ipsr, 16);
    b.expect("RETTOBASE", c.read<uint32_t>(0xE000ED04) >> 11 & 1, 1);
    c.pulseIrq(1);
    b.step(2);
    b.expect("more urgent", c.ipsr, 17);
    b.expect("lr", c.r[14], 0xFFFFFFF1);
    b.expect("RETTOBASE", c.read<uint32_t>(0xE000ED04) >> 11 & 1, 0);

    interrupts("subpriority does not interrupt");
    c.aircr = 0x600; // one group bit
    c.prio[16] = 0x70;
    c.prio[17] = 0x10;
    c.pulseIrq(0);
    b.step(2);
    c.pulseIrq(1);
    b.step(2);
    b.expect("exception", c.ipsr, 16);

    interrupts("BASEPRI");
    c.prio[16] = 0x80;
    c.prio[17] = 0x40;
    c.basepri = 0x80;
    c.pulseIrq(0);
    b.step(2);
    b.expect("held back", c.ipsr, 0);
    c.pulseIrq(1);
    b.step(2);
    b.expect("more urgent", c.ipsr, 17);

    interrupts("PRIMASK");
    b.put(kCode, { 0xB672, 0xBF00, 0xB662, 0xE7FE }); // cpsid i; nop; cpsie i
    b.step();
    c.pulseIrq(3);
    b.step();
    b.expect("held back", c.ipsr, 0);
    b.step(2);
    b.expect("after CPSIE", c.ipsr, 19);
    b.expect("stacked pc", b.stacked(6), kCode + 6);

    interrupts("line that stays asserted");
    b.put(b.handler(16), { 0x4770 });
    c.setIrqLevel(0, true);
    b.step(3);
    b.expect("comes again", c.pending[16] || c.active[16], 1);
    c.setIrqLevel(0, false);
    b.step(3);
    b.expect("ends", c.pending[16] || c.active[16], 0);

    interrupts("WFI with PRIMASK");
    b.put(kCode, { 0xBF30, 0x3001, 0xE7FE }); // wfi; adds r0, #1
    c.primask = 1;
    b.step(4);
    b.expect("asleep", c.r[0], 0x1000);
    c.pulseIrq(0);
    b.step(2);
    b.expect("awake", c.r[0], 0x1001);
    b.expect("no handler", c.ipsr, 0);

    interrupts("WFE and SEV");
    b.put(kCode, { 0xBF40, 0xBF20, 0x3001, 0xBF20, 0x3001 }); // sev; wfe; adds; wfe; adds
    b.step(3);
    b.expect("event was there", c.r[0], 0x1001);
    b.step(4);
    b.expect("asleep", c.r[0], 0x1001);
    b.put(b.handler(16), { 0x4770 });
    c.pulseIrq(0);
    b.step(3);
    b.expect("awake after the interrupt", c.r[0], 0x1002);

    b.begin("SysTick", { 0xE7FE });
    c.write<uint32_t>(0xE000E014, 999);
    c.write<uint32_t>(0xE000E018, 0);
    c.write<uint32_t>(0xE000E010, 7);
    int ticks = 0;
    while (c.cycles < 100000)
    {
        bool was = c.active[15];
        b.step();
        ticks += c.active[15] && !was;
    }
    b.expect("count of interrupts in 100 periods", ticks == 99 || ticks == 100, 1);
    b.expect("count flag", c.read<uint32_t>(0xE000E010) >> 16 & 1, 1);
    b.expect("pc", c.npc >> 12 == kCode >> 12 || c.npc >> 12 == kHandlers >> 12, 1);
}

// The firmware builds its microsecond clock from these two registers.
void timerReads(Bench& b)
{
    Cpu& c = b.c;
    for (int lead = 0; lead < 30; lead++)
    {
        b.begin("reading SysTick around its wrap", { 0x6802, 0x680B }); // ldr r2, [r0]; ldr r3, [r1]
        c.primask = 1;
        c.write<uint32_t>(0xE000E014, 999);
        c.write<uint32_t>(0xE000E010, 7);
        c.r[0] = 0xE000E018;
        c.r[1] = 0xE000ED04;
        uint64_t wrap = c.cycles + 1000;
        c.cycles = wrap - lead;
        b.step(2);
        bool pending = c.r[3] >> 26 & 1;
        b.expect("counter in range", c.r[2] <= 999, 1);
        // A reloaded counter has to come with a pending interrupt.
        b.expect("wrap without interrupt", c.r[2] > 500 && !pending, 0);
        b.expect("counter", c.r[2], lead >= 2 ? lead - 2 : 1000 + lead - 2);
    }
}

void systemRegisters(Bench& b)
{
    Cpu& c = b.c;
    b.begin("BASEPRI_MAX", { 0xF380, 0x8812, 0xF381, 0x8812, 0xF3EF, 0x8211 }); // msr basepri_max, r0/r1; mrs r2, basepri
    c.r[0] = 0x40;
    c.r[1] = 0x80;
    b.step(3);
    b.expect("BASEPRI", c.r[2], 0x40);

    b.begin("SP keeps its low bits clear", { 0xF10D, 0x0D03, 0x4685 }); // add.w sp, sp, #3; mov sp, r0
    c.r[0] = kStack + 7;
    b.step();
    b.expect("after ADD", c.r[13], kStack);
    b.step();
    b.expect("after MOV", c.r[13], kStack + 4);

    b.begin("FPSCR reads the flags", { 0xEE31, 0x0A82, 0xEEF1, 0x2A10, 0xEEE1, 0x1A10, 0xEEF1, 0x3A10 });
    c.s[3] = 0x7F7FFFFF; // vadd of two huge numbers; vmrs r2; vmsr r1; vmrs r3
    c.s[4] = 0x7F7FFFFF;
    c.s[5] = 0x7F7FFFFF;
    c.r[1] = 0;
    b.step(4);
    b.expect("overflow and inexact", c.r[2], 20);
    b.expect("cleared", c.r[3], 0);

    b.begin("bit-band", { 0x6001, 0x6802 }); // str r1, [r0]; ldr r2, [r0]
    c.write<uint32_t>(0x20003000, 0);
    c.r[0] = 0x22000000 + 0x3000 * 32 + 5 * 4;
    c.r[1] = 1;
    b.step(2);
    b.expect("word", c.read<uint32_t>(0x20003000), 32);
    b.expect("alias", c.r[2], 1);

    b.begin("code that changes itself", { 0x3001, 0x3001, 0xE7FC }); // adds r0, #1 (twice); b kCode
    b.step(3);
    c.write<uint16_t>(kCode + 2, 0x3010); // adds r0, #16
    b.step(3);
    b.expect("r0", c.r[0], 0x1000 + 3 + 16);
}
} // namespace

int main()
{
    Bench b;
    faults(b);
    exceptions(b);
    priorities(b);
    timerReads(b);
    systemRegisters(b);
    printf("%d exception and system cases, %d checks failed\n", b.cases, b.failures);
    return b.failures ? 1 : 0;
}
