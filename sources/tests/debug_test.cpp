// Tests of the debugger (debug.h) with a real firmware.
//   debug_test <firmware.ptf>
// The most important thing: a machine that was watched, stopped and stepped
// has to be in exactly the same state afterwards as one that just ran.
#include "../src/debug.h"

#include <cstdio>
#include <mutex>
#include <thread>

static int failures = 0;
static std::mutex printing;
static void check(bool ok, const std::string& what)
{
    std::lock_guard lock(printing);
    printf("%s %s\n", ok ? "ok    " : "FAILED", what.c_str());
    failures += !ok;
}
static std::unique_ptr<Soc> start(const char* firmware)
{
    auto soc = std::make_unique<Soc>();
    std::string error;
    if (!soc->loadFirmware(firmware, error))
    {
        printf("%s\n", error.c_str());
        exit(2);
    }
    soc->reset();
    return soc;
}
static uint64_t hash(uint64_t h, const void* data, size_t n)
{
    for (size_t i = 0; i < n; i++)
        h = (h ^ ((const uint8_t*)data)[i]) * 0x100000001B3ull;
    return h;
}
// Everything a difference would show up in sooner or later
static uint64_t fingerprint(Soc& s)
{
    Cpu& c = s.cpu;
    uint64_t h = 0xCBF29CE484222325ull;
    h = hash(h, c.r, sizeof(uint32_t) * 15);
    uint32_t more[] = { c.currentPc(), c.xpsr(), c.fpscr, c.spOther, c.basepri, c.primask };
    h = hash(h, more, sizeof(more));
    h = hash(h, c.s, sizeof(c.s));
    h = hash(h, &c.cycles, 8);
    h = hash(h, &c.instructions, 8);
    h = hash(h, c.sram.data(), c.sram.size());
    h = hash(h, c.sdram.data(), 0x100000);
    return hash(h, &s.display.bytesWritten, 8);
}
constexpr uint64_t kMs = 180000;

// Runs until the debugger stops the machine
static bool untilStop(Debugger& d, Soc& s, int ms = 2000)
{
    for (int i = 0; i < ms && !d.paused(); i++)
        d.run(s, kMs);
    return d.paused();
}
// Goes on to exactly this cycle
static void runTo(Soc& s, uint64_t cycle) { s.run(cycle - s.cpu.cycles); }

int main(int argc, char** argv)
{
    if (argc < 2)
        return 2;
    setvbuf(stdout, nullptr, _IONBF, 0); // the last lines are there even after a crash
    const uint64_t kStart = 1500 * kMs, kEnd = 2500 * kMs;
    auto plain = start(argv[1]);
    runTo(*plain, kStart);
    uint64_t atStart = fingerprint(*plain);
    runTo(*plain, kEnd);
    uint64_t atEnd = fingerprint(*plain);
    std::string report = plain->unknownReport();

    // Watching: every register of every peripheral, the chips, code and memory
    std::jthread watching([&] {
        auto s = start(argv[1]);
        Debugger d;
        d.attach(*s);
        DebugSnapshot shot;
        size_t readable = 0;
        for (int ms = 0; s->cpu.cycles < kEnd; ms++)
        {
            d.run(*s, std::min(kMs, kEnd - s->cpu.cycles));
            if (ms % 50 == 0)
            {
                uint8_t v;
                readable = 0;
                for (uint32_t a = 0x40000000; a < 0x40100000; a++)
                    readable += s->peek(a, v);
                for (uint32_t a = 0xE000E000; a < 0xE000F000; a++)
                    s->peek(a, v);
                d.view.memoryAddress = 0x14000000 + (uint32_t)ms;
                d.snapshot(*s, shot);
            }
        }
        runTo(*s, kEnd);
        check(fingerprint(*s) == atEnd, "looking at everything changes nothing");
        check(s->unknownReport() == report, "looking does not count as an access of the firmware");
        check(readable > 0xF0000, "peripheral registers are readable");
        uint8_t v;
        check(!s->peek(0x400B1020, v) && !s->peek(0x400AC038, v) && !s->peek(0x40066004, v),
              "data registers with side effects are left out");
        check(shot.ics.size() >= 25, "the state of all chips: " + std::to_string(shot.ics.size()));
        uint64_t counted = shot.sleepCycles, handlers = 0;
        for (uint64_t v : shot.exceptionCycles)
            counted += v;
        for (size_t i = 1; i < shot.exceptionCycles.size(); i++)
            handlers += shot.exceptionCycles[i];
        check(counted == shot.cycles, "main program, interrupts and sleep make up all cycles");
        check(handlers > 0 && handlers < shot.cycles, "interrupts were counted: " + std::to_string(handlers * 100.0 / (double)shot.cycles) + " %");
        check(shot.listWords > 1 && shot.listWords <= shot.listPeak && shot.listPeak <= 2048,
              "length of the display list: " + std::to_string(shot.listWords) + ", longest " + std::to_string(shot.listPeak));
        bool possible = true;
        for (const auto& ic : shot.ics)
            possible &= ic.busy <= shot.cycles;
        check(possible, "no chip was busy for longer than the machine ran");
        std::lock_guard lock(printing);
        for (const auto& ic : shot.ics)
            printf("       %-11s %-24s %-52s %10.0f Hz %12llu clocks %12llu busy %10llu %s\n", ic.name, ic.function,
                   ic.state.c_str(), ic.clock, (unsigned long long)ic.cycles, (unsigned long long)ic.busy,
                   (unsigned long long)ic.operations, ic.unit);
    });

    // Single steps, and finding a call to work with
    uint32_t call = 0, callSp = 0;
    int callLength = 0;
    {
        auto s = start(argv[1]);
        Debugger d;
        d.attach(*s);
        runTo(*s, kStart);
        check(fingerprint(*s) == atStart, "the machine is deterministic");
        d.pause(*s);
        uint64_t before = s->cpu.cycles;
        check(!d.run(*s, kMs) && s->cpu.cycles == before, "a stopped machine stands still");
        bool single = true;
        for (int i = 0; i < 300000; i++)
        {
            uint32_t pc = s->cpu.currentPc();
            uint64_t instructions = s->cpu.instructions;
            DebugSnapshot shot;
            if (!call && i > 1000 && s->cpu.ipsr == 0)
            {
                d.view.codeAddress = pc;
                d.view.followPc = false;
                d.view.codeLines = 1;
                d.view.memoryLength = 0;
                d.snapshot(*s, shot);
                if (shot.code[0].instruction.kind == decltype(shot.code[0].instruction.kind)::kCall)
                {
                    call = pc;
                    callSp = s->cpu.r[13];
                    callLength = shot.code[0].length;
                }
            }
            d.stepInto(*s);
            single &= d.paused() && s->cpu.instructions == instructions + 1;
        }
        check(single, "300000 single steps, one instruction each");
        d.resume(*s);
        while (s->cpu.cycles < kEnd)
            d.run(*s, std::min(kMs, kEnd - s->cpu.cycles));
        check(fingerprint(*s) == atEnd, "single steps change nothing");
    }
    check(call != 0, "found a call");
    printf("       at %08X\n", call);

    // Breakpoints, step over, into and out
    uint64_t afterOver = 0;
    std::jthread calls([&] {
    for (int way = 0; way < 2; way++)
    {
        auto s = start(argv[1]);
        Debugger d;
        d.attach(*s);
        runTo(*s, kStart);
        d.toggleBreakpoint(*s, call);
        check(untilStop(d, *s) && s->cpu.currentPc() == call, "stops at the breakpoint, before the instruction");
        while (s->cpu.r[13] != callSp && d.paused()) // the same call from elsewhere
        {
            d.resume(*s);
            untilStop(d, *s);
        }
        if (way == 0)
        {
            d.stepOver(*s);
            check(untilStop(d, *s) && s->cpu.currentPc() == call + (uint32_t)callLength && s->cpu.r[13] == callSp,
                  "step over stops behind the call");
            afterOver = fingerprint(*s);
        }
        else
        {
            d.stepInto(*s);
            check(d.paused() && s->cpu.currentPc() != call + (uint32_t)callLength, "step into enters the function");
            d.stepOut(*s);
            check(untilStop(d, *s) && s->cpu.currentPc() == call + (uint32_t)callLength && s->cpu.r[13] == callSp,
                  "step out returns behind the call");
            check(fingerprint(*s) == afterOver, "both ways lead to the same state");
        }
        int hits = 0;
        d.resume(*s);
        while (s->cpu.cycles < kEnd && hits < 200)
        {
            d.run(*s, std::min(kMs, kEnd - s->cpu.cycles));
            if (d.paused())
            {
                hits++;
                d.resume(*s);
            }
        }
        d.toggleBreakpoint(*s, call);
        while (s->cpu.cycles < kEnd)
            check(d.run(*s, kEnd - s->cpu.cycles), "a removed breakpoint is gone");
        check(fingerprint(*s) == atEnd, "breakpoints change nothing (" + std::to_string(hits) + " more hits)");
    }
    });

    // Run to a line; breakpoints survive switching off and on
    std::jthread lines([&] {
        auto s = start(argv[1]);
        Debugger d;
        d.toggleBreakpoint(*s, call);
        d.attach(*s);
        check(untilStop(d, *s, 3000) && s->cpu.currentPc() == call, "a breakpoint set before the start");
        d.runTo(*s, call + (uint32_t)callLength);
        bool reached = untilStop(d, *s);
        DebugSnapshot shot;
        d.snapshot(*s, shot);
        check(reached && s->cpu.currentPc() != 0 && shot.paused && !shot.reason.empty(), "run to a line: " + shot.reason);
        bool onView = false;
        for (const auto& l : shot.code)
            onView |= l.address == shot.pc;
        check(onView, "the program counter is on view after a stop");
        s = start(argv[1]);
        d.attach(*s);
        check(!d.paused() && untilStop(d, *s, 3000) && s->cpu.currentPc() == call, "breakpoints survive a restart");
        s->reset();
        d.resume(*s);
        check(untilStop(d, *s, 3000) && s->cpu.currentPc() == call, "breakpoints survive a reset");
    });

    // SPI2 of the display: a firmware may clear TFFF, but there is always room in the FIFO.
    {
        Soc s;
        s.ioWrite(0x400AC02C, 0xFFFFFFFF, 4);
        check(s.ioRead(0x400AC02C, 4) & 0x02000000, "the display SPI is ready again after its flags were cleared");
    }

    // Watches: a word that changes is found by comparing two moments
    {
        auto s = start(argv[1]);
        Debugger d;
        d.attach(*s);
        runTo(*s, kStart);
        std::vector<uint8_t> old = s->cpu.sram;
        runTo(*s, kStart + 5 * kMs);
        uint32_t at = 0;
        for (uint32_t i = 0; i < old.size() && !at; i += 4)
            if (memcmp(&old[i], &s->cpu.sram[i], 4) != 0)
                at = Cpu::kSramBase + i;
        check(at != 0, "found a word that changes");
        d.toggleWatch(*s, at, 4);
        uint32_t offset = at - Cpu::kSramBase;
        int stops = 0;
        bool right = true;
        for (; stops < 50 && s->cpu.cycles < kEnd - 50 * kMs; stops++)
        {
            if (!untilStop(d, *s, 100))
                break;
            right &= s->cpu.watchHit.address < at + 4 && s->cpu.watchHit.address + 128 > at;
            d.resume(*s);
        }
        check(stops > 0 && right, "watched word: " + std::to_string(stops) + " stops");
        d.clearStops(*s);
        old.assign(s->cpu.sram.begin() + offset, s->cpu.sram.begin() + offset + 4);
        d.resume(*s);
        while (s->cpu.cycles < kEnd)
            if (!d.run(*s, kEnd - s->cpu.cycles))
            {
                check(false, "no stops after they were removed");
                break;
            }
        check(fingerprint(*s) == atEnd, "watches change nothing");
    }
    watching.join();
    calls.join();
    lines.join();
    printf(failures ? "%d debugger tests FAILED\n" : "all debugger tests passed\n", failures);
    return failures != 0;
}
